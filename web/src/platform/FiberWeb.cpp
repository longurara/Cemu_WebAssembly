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

extern void __OSWebReleaseSchedulerLockForSwitch();
extern void __OSWebAcquireSchedulerLockAfterSwitch();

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
	constexpr size_t MAX_CACHED_FIBER_LOCALS = 16;

	struct CachedFiberLocals
	{
		size_t count{0};
		void* addrs[MAX_CACHED_FIBER_LOCALS]{};
		size_t sizes[MAX_CACHED_FIBER_LOCALS]{};
	};
	thread_local CachedFiberLocals t_cachedLocals{};

	static inline const CachedFiberLocals& GetCachedFiberLocals()
	{
		auto& list = GetFiberLocals();
		if (t_cachedLocals.count != list.size()) [[unlikely]]
		{
			size_t n = std::min(list.size(), MAX_CACHED_FIBER_LOCALS);
			for (size_t i = 0; i < n; i++)
			{
				t_cachedLocals.addrs[i] = list[i].getAddr();
				t_cachedLocals.sizes[i] = list[i].size;
			}
			t_cachedLocals.count = list.size();
		}
		return t_cachedLocals;
	}

	// 3-state binary semaphore on top of wasm futex (libc++'s std::binary_semaphore falls back to
	// polling with sleep backoff on Emscripten, which made every fiber switch cost ~16ms):
	//   0 = locked, no waiter sleeping in futex
	//   1 = unlocked (signaled)
	//   2 = locked, waiter sleeping in futex (requires futex_wake)
	struct FutexSemaphore
	{
		std::atomic<uint32> state{0};

		void release()
		{
			uint32 prev = state.exchange(1, std::memory_order_acq_rel);
			if (prev == 2)
				emscripten_futex_wake(&state, 1);
		}
		void acquire()
		{
			// Fiber switches are often short ping-pongs between two threads on the same core:
			// spin briefly in pure Wasm (~10-20 us with zero JS FFI emscripten_get_now() crossings)
			// before parking in the futex.
			for (uint32 i = 0; i < 4096; i++)
			{
				if (state.load(std::memory_order_relaxed) == 1)
				{
					uint32 expected = 1;
					if (state.compare_exchange_strong(expected, 0, std::memory_order_acquire))
						return;
				}
			}
			while (true)
			{
				uint32 cur = state.load(std::memory_order_relaxed);
				if (cur == 1)
				{
					if (state.compare_exchange_strong(cur, 0, std::memory_order_acquire))
						return;
					continue;
				}
				if (cur == 0)
				{
					if (!state.compare_exchange_strong(cur, 2, std::memory_order_acq_rel))
						continue;
				}
				emscripten_futex_wait(&state, 2, INFINITY);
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
		const CachedFiberLocals& c = GetCachedFiberLocals();
		if (c.count <= MAX_CACHED_FIBER_LOCALS) [[likely]]
		{
			size_t off = 0;
			for (size_t i = 0; i < c.count; i++)
			{
				memcpy(blob + off, c.addrs[i], c.sizes[i]);
				off += c.sizes[i];
			}
			return;
		}
		size_t off = 0;
		for (auto& e : GetFiberLocals())
		{
			memcpy(blob + off, e.getAddr(), e.size);
			off += e.size;
		}
	}

	void RestoreFiberLocals(const uint8* blob)
	{
		const CachedFiberLocals& c = GetCachedFiberLocals();
		if (c.count <= MAX_CACHED_FIBER_LOCALS) [[likely]]
		{
			size_t off = 0;
			for (size_t i = 0; i < c.count; i++)
			{
				memcpy(c.addrs[i], blob + off, c.sizes[i]);
				off += c.sizes[i];
			}
			return;
		}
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

std::atomic<uint32> g_webFibersLive{0};
std::atomic<uint32> g_webFibersPeak{0};
std::atomic<uint32> g_webFibersCreated{0};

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
	{
		g_webFibersLive.fetch_sub(1, std::memory_order_relaxed);
		delete impl;
		return nullptr;
	}
	RestoreFiberLocals(impl->tlsBlob);
	__OSWebAcquireSchedulerLockAfterSwitch();
	impl->entry(impl->userParam);
	// a fiber entry function must never return (same contract as Win32 fibers)
	fprintf(stderr, "[Fiber] fiber entry returned\n");
	g_webFibersLive.fetch_sub(1, std::memory_order_relaxed);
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
		// the backing thread is parked inside wake.acquire(); save pthread handle before waking it to delete impl
		pthread_t th = impl->thread;
		impl->exitRequested = true;
		impl->wake.release();
		pthread_detach(th);
	}
	else if (!impl->threadStarted)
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
	const bool needCreate = !target->threadStarted;
	if (needCreate)
		target->threadStarted = true;
	// Release the raw global scheduler mutex across pthread creation and cross-worker futex handoff.
	// target is already marked STATE_RUNNING (removed from all run queues) or is per-core idle, and leaving
	// has already saved its PPC context; releasing here prevents the 12-25us futex wake and 1-5ms pthread_create
	// from stalling the other two PPC cores and the Latte GPU thread.
	__OSWebReleaseSchedulerLockForSwitch();
	if (needCreate)
	{
		pthread_attr_t attr;
		pthread_attr_init(&attr);
		// Guest JIT code runs on V8's native JS/Wasm call stack; 256 KiB C++ shadow stack is plenty for HLE calls
		pthread_attr_setstacksize(&attr, 256 * 1024);
		if (pthread_create(&target->thread, &attr, FiberThreadMain, &targetFiber) != 0)
		{
			fprintf(stderr, "[Fiber] pthread_create failed\n");
			abort();
		}
		pthread_attr_destroy(&attr);
		g_webFibersCreated.fetch_add(1, std::memory_order_relaxed);
		uint32 live = g_webFibersLive.fetch_add(1, std::memory_order_relaxed) + 1;
		uint32 peak = g_webFibersPeak.load(std::memory_order_relaxed);
		while (live > peak && !g_webFibersPeak.compare_exchange_weak(peak, live, std::memory_order_relaxed)) {}
	}
	const bool prof = FiberWakeProf();
	if (prof)
		target->releaseTime = emscripten_get_now();
	target->wake.release();
	leaving->wake.acquire();
	if (leaving->exitRequested)
	{
		g_webFibersLive.fetch_sub(1, std::memory_order_relaxed);
		delete leaving;
		pthread_exit(nullptr);
	}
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
	RestoreFiberLocals(leaving->tlsBlob);
	__OSWebAcquireSchedulerLockAfterSwitch();
}

void* Fiber::GetFiberPrivateData()
{
	return sCurrentFiber->m_privateData;
}
