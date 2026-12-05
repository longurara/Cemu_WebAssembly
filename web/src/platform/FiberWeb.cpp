// Fiber implementation for WebAssembly.
//
// WebAssembly has no way to switch stacks (no ucontext, Asyncify cannot instrument JIT code),
// so every Fiber is backed by a real pthread. Only one thread of a "fiber group" runs at a
// time: Switch() wakes the target thread and blocks the current one.
//
// Cemu relies on a few thread_local variables following the *logical* host thread across fiber
// switches (e.g. the current PPC interpreter instance, the scheduler fiber, the core index).
// Those variables are registered via FIBER_LOCAL_REGISTER and copied from the leaving thread to
// the entering thread on every switch.
#include "util/Fiber/Fiber.h"
#include <pthread.h>
#include <emscripten/threading.h>
#include <emscripten.h>
#include <atomic>
#include <vector>
#include <cstring>
#include <cstdio>

namespace
{
	struct FiberLocalEntry
	{
		void* (*getAddr)();
		size_t size;
	};

	std::vector<FiberLocalEntry>& GetFiberLocals()
	{
		static std::vector<FiberLocalEntry> s_list;
		return s_list;
	}

	constexpr size_t MAX_TLS_BLOB = 256;

	// binary semaphore on top of the wasm futex (libc++'s std::binary_semaphore falls back to
	// polling with sleep backoff on Emscripten, which made every fiber switch cost ~16ms)
	struct FutexSemaphore
	{
		std::atomic<uint32> state{0};
		void release()
		{
			state.store(1, std::memory_order_release);
			emscripten_futex_wake(&state, 1);
		}
		void acquire()
		{
			// fiber switches are often short ping-pongs between two threads: spin briefly before sleeping,
			// waking a thread from the futex costs tens of microseconds in browsers
			const double t0 = emscripten_get_now();
			for (uint32 i = 0; i < 1u << 20; i++)
			{
				if (state.load(std::memory_order_relaxed) != 0)
				{
					uint32 expected = 1;
					if (state.compare_exchange_strong(expected, 0, std::memory_order_acquire))
						return;
				}
				if ((i & 255) == 255 && emscripten_get_now() - t0 > 0.02)
					break;
			}
			while (true)
			{
				uint32 expected = 1;
				if (state.compare_exchange_strong(expected, 0, std::memory_order_acquire))
					return;
				emscripten_futex_wait(&state, 0, INFINITY);
			}
		}
	};

	struct FiberImpl
	{
		FutexSemaphore wake;
		double releaseTime{0};
		pthread_t thread{};
		bool threadStarted{false};
		std::atomic_bool exitRequested{false};
		void (*entry)(void*){nullptr};
		void* userParam{nullptr};
		uint8 tlsBlob[MAX_TLS_BLOB];
	};

	thread_local Fiber* sCurrentFiber{};

	void SaveFiberLocals(uint8* blob)
	{
		size_t off = 0;
		for (auto& e : GetFiberLocals())
		{
			memcpy(blob + off, e.getAddr(), e.size);
			off += e.size;
		}
	}

	void RestoreFiberLocals(const uint8* blob)
	{
		size_t off = 0;
		for (auto& e : GetFiberLocals())
		{
			memcpy(e.getAddr(), blob + off, e.size);
			off += e.size;
		}
	}
} // namespace

FiberLocalRegistrar::FiberLocalRegistrar(void* (*getAddr)(), size_t size)
{
	size_t total = size;
	for (auto& e : GetFiberLocals())
		total += e.size;
	if (total > MAX_TLS_BLOB)
	{
		fprintf(stderr, "[Fiber] too many fiber-local variables\n");
		abort();
	}
	GetFiberLocals().push_back({getAddr, size});
}

struct FiberThreadStart
{
	Fiber* fiber;
};

static void* FiberThreadMain(void* arg)
{
	Fiber* fiber = (Fiber*)arg;
	FiberImpl* impl = (FiberImpl*)fiber->GetImplData();
	sCurrentFiber = fiber;
	impl->wake.acquire(); // wait until somebody switches to us
	if (impl->exitRequested)
		return nullptr;
	RestoreFiberLocals(impl->tlsBlob);
	impl->entry(impl->userParam);
	// a fiber entry function must never return (same contract as Win32 fibers)
	fprintf(stderr, "[Fiber] fiber entry returned\n");
	return nullptr;
}

Fiber::Fiber(void (*FiberEntryPoint)(void* userParam), void* userParam, void* privateData) : m_privateData(privateData)
{
	FiberImpl* impl = new FiberImpl();
	impl->entry = FiberEntryPoint;
	impl->userParam = userParam;
	m_implData = impl;
}

Fiber::Fiber(void* privateData) : m_privateData(privateData)
{
	FiberImpl* impl = new FiberImpl();
	impl->threadStarted = true;
	impl->thread = pthread_self();
	m_implData = impl;
}

Fiber::~Fiber()
{
	FiberImpl* impl = (FiberImpl*)m_implData;
	if (impl->threadStarted && impl->thread != pthread_self() && impl->entry)
	{
		// the backing thread is parked inside wake.acquire(); let it exit
		impl->exitRequested = true;
		impl->wake.release();
		pthread_detach(impl->thread);
	}
	// note: impl is intentionally leaked if the thread may still touch it
	if (!impl->threadStarted)
		delete impl;
}

Fiber* Fiber::PrepareCurrentThread(void* privateData)
{
	cemu_assert_debug(sCurrentFiber == nullptr);
	sCurrentFiber = new Fiber(privateData);
	return sCurrentFiber;
}

std::atomic<uint64> g_webFiberSwitches{0};
std::atomic<uint64> g_webFiberWakeNs{0};   // sum of release -> resumed latency
std::atomic<uint64> g_webFiberSlowWakes{0}; // wakes that took over 20us (target was sleeping in the futex)
static bool FiberWakeProf() { static const bool s_on = getenv("CEMU_WEB_PROF") != nullptr; return s_on; }

void Fiber::Switch(Fiber& targetFiber)
{
	g_webFiberSwitches.fetch_add(1, std::memory_order_relaxed);
	Fiber* leavingFiber = sCurrentFiber;
	FiberImpl* leaving = (FiberImpl*)leavingFiber->m_implData;
	FiberImpl* target = (FiberImpl*)targetFiber.m_implData;
	if (&targetFiber == leavingFiber)
		return;
	SaveFiberLocals(target->tlsBlob);
	if (!target->threadStarted)
	{
		target->threadStarted = true;
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		pthread_attr_setstacksize(&attr, 2 * 1024 * 1024);
		if (pthread_create(&target->thread, &attr, FiberThreadMain, &targetFiber) != 0)
		{
			fprintf(stderr, "[Fiber] pthread_create failed\n");
			abort();
		}
		pthread_attr_destroy(&attr);
	}
	std::atomic_thread_fence(std::memory_order_seq_cst);
	const bool prof = FiberWakeProf();
	if (prof)
		target->releaseTime = emscripten_get_now();
	target->wake.release();
	leaving->wake.acquire();
	if (leaving->exitRequested)
		pthread_exit(nullptr);
	if (prof)
	{
		double lat = emscripten_get_now() - leaving->releaseTime;
		if (lat >= 0 && lat < 1000.0)
		{
			g_webFiberWakeNs.fetch_add((uint64)(lat * 1e6), std::memory_order_relaxed);
			if (lat > 0.02)
				g_webFiberSlowWakes.fetch_add(1, std::memory_order_relaxed);
		}
	}
	std::atomic_thread_fence(std::memory_order_seq_cst);
	RestoreFiberLocals(leaving->tlsBlob);
}

void* Fiber::GetFiberPrivateData()
{
	return sCurrentFiber->m_privateData;
}
