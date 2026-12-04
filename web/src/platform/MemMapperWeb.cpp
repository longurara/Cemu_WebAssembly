// MemMapper for WebAssembly (wasm32, 4GB linear memory)
//
// Cemu reserves a contiguous 4GB window and accesses guest memory as memory_base + guestAddr.
// In wasm32 pointer arithmetic wraps modulo 2^32, so we pick a base such that the whole 4GB
// guest space aliases the wasm linear memory itself:
//
//   host = (GUEST_BASE + guest) mod 2^32,  GUEST_BASE = 0xAFFF0000
//
//   guest 0x00000000..0x4FFFFFFF (code, MEM2)          -> host 0xAFFF0000..0xFFFEFFFF
//   guest 0x50000000..0x5000FFFF (unused)              -> host 0xFFFF0000.. (last page, not allocatable)
//   guest 0x50010000..0x9FFFFFFF (unused gap)          -> host 0x00000000..0x4FFEFFFF  <- Emscripten heap
//   guest 0xA0000000..0xFFFFFFFF (overlay, MEM1, ...)  -> host 0x4FFF0000..0xAFFEFFFF
//
// Therefore the host heap (static data, stacks, malloc) must stay below HOST_HEAP_LIMIT.
#include "util/MemMapper/MemMapper.h"
#include <emscripten/heap.h>
#include <unistd.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>

namespace MemMapper
{
	static constexpr uintptr_t GUEST_BASE = 0xAFFF0000u;
	static constexpr uintptr_t HOST_HEAP_LIMIT = 0x4FFF0000u;
	static constexpr size_t WASM_MAX_MEMORY = 0xFFFF0000u;

	static bool s_guestWindowReady = false;

	static void EnsureFullMemory()
	{
		if (s_guestWindowReady)
			return;
		if (emscripten_get_heap_size() < WASM_MAX_MEMORY)
		{
			if (!emscripten_resize_heap(WASM_MAX_MEMORY))
			{
				fprintf(stderr, "[MemMapper] FATAL: unable to grow wasm memory to 4GB\n");
				abort();
			}
		}
		uintptr_t brk = (uintptr_t)sbrk(0);
		if (brk >= HOST_HEAP_LIMIT)
		{
			fprintf(stderr, "[MemMapper] FATAL: host heap (0x%08x) overlaps guest window\n", (unsigned)brk);
			abort();
		}
		s_guestWindowReady = true;
	}

	static bool IsInGuestWindow(void* p)
	{
		uintptr_t a = (uintptr_t)p;
		return a >= HOST_HEAP_LIMIT && a < WASM_MAX_MEMORY;
	}

	size_t GetPageSize()
	{
		return 4096;
	}

	void* ReserveMemory(void* baseAddr, size_t size, PAGE_PERMISSION permissionFlags)
	{
		// MMU reserves (size_t)0x100000000 which truncates to 0 on wasm32
		if (baseAddr == nullptr && (size == 0 || (uint64)size == 0x100000000ull))
		{
			EnsureFullMemory();
			return (void*)GUEST_BASE;
		}
		if (baseAddr != nullptr)
			return nullptr; // fixed host addresses are not supported
		size_t sz = (size + 4095) & ~(size_t)4095;
		void* p = aligned_alloc(4096, sz);
		if (p)
			memset(p, 0, sz);
		return p;
	}

	void FreeReservation(void* baseAddr, size_t size)
	{
		if (baseAddr == (void*)GUEST_BASE)
			return;
		free(baseAddr);
	}

	void* AllocateMemory(void* baseAddr, size_t size, PAGE_PERMISSION permissionFlags, bool fromReservation)
	{
		if (fromReservation)
		{
			// memory inside a reservation is always backed; committing == zeroing
			if (baseAddr && IsInGuestWindow(baseAddr))
				memset(baseAddr, 0, size);
			return baseAddr;
		}
		if (baseAddr != nullptr)
			return nullptr;
		size_t sz = (size + 4095) & ~(size_t)4095;
		void* p = aligned_alloc(4096, sz);
		if (p)
			memset(p, 0, sz);
		return p;
	}

	void FreeMemory(void* baseAddr, size_t size, bool fromReservation)
	{
		if (fromReservation)
		{
			if (IsInGuestWindow(baseAddr))
				memset(baseAddr, 0, size);
			return;
		}
		free(baseAddr);
	}
}; // namespace MemMapper
