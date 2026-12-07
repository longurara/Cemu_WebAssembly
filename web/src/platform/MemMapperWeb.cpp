// MemMapper for WebAssembly (wasm32, compact 2.31GB initial -> 4GB max linear memory)
//
// Cemu reserves a contiguous 4GB window and accesses guest memory as memory_base + guestAddr.
// In wasm32 pointer arithmetic wraps modulo 2^32, so we pick a base such that all standard Wii U
// regions (host heap + FGBUCKET/MEM1/SHARED/HIGHMEM + CODE/MEM2) fit inside 2.31GB (0x94000000),
// while optional OVERLAY_AREA (0xA0000000..0xBBFFFFFF) grows memory to 4GB on demand:
//
//   host = (GUEST_BASE + guest) mod 2^32,  GUEST_BASE = 0x43FF0000
//
//   host 0x00000000..0x23FEFFFF (576 MiB)              <- Emscripten host heap (static, stacks, malloc)
//   guest 0xE0000000..0xFFFFFFFF (FGBUCKET, MEM1, ...) -> host 0x23FF0000..0x43FEFFFF (512 MiB)
//   guest 0x00000000..0x4FFFFFFF (code, MEM2)          -> host 0x43FF0000..0x93FEFFFF (1280 MiB)
//   --- initial wasm memory ends at 0x94000000 (2368 MiB, saving ~1.69 GiB commit vs 4 GiB!) ---
//   guest 0x50000000..0x9FFFFFFF (unused gap)          -> host 0x93FF0000..0xE3FEFFFF (uncommitted unless OVERLAY)
//   guest 0xA0000000..0xBBFFFFFF (optional OVERLAY)    -> host 0xE3FF0000..0xFFFEFFFF (grows to 4 GiB on demand)
//
// Therefore the host heap (static data, stacks, malloc) must stay below HOST_HEAP_LIMIT.
#include "util/MemMapper/MemMapper.h"
#include <emscripten/heap.h>
#include <unistd.h>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cstdio>

namespace MemMapper
{
	static constexpr uintptr_t GUEST_BASE = 0x43FF0000u;
	static constexpr uintptr_t HOST_HEAP_LIMIT = 0x23FF0000u;
	static constexpr size_t WASM_INITIAL_MEMORY = 0x94000000u;
	static constexpr size_t WASM_MAX_MEMORY = 0xFFFF0000u;
	// Guest window [HOST_HEAP_LIMIT, WASM_MAX_MEMORY) = 3520 MiB divided into 64 KiB (Wasm page) chunks -> 56,320 chunks.
	// Wasm linear memory starts zero-initialized by spec, so we skip memset(0) on first-ever allocation
	// of each chunk to avoid eagerly page-faulting ~1.45-1.9 GB of unused guest RAM into physical RSS.
	static constexpr size_t GUEST_CHUNK_SHIFT = 16;
	static constexpr size_t GUEST_CHUNK_SIZE = (size_t)1 << GUEST_CHUNK_SHIFT;
	static constexpr size_t GUEST_NUM_CHUNKS = (WASM_MAX_MEMORY - HOST_HEAP_LIMIT) >> GUEST_CHUNK_SHIFT;
	static std::atomic<uint64> s_guestChunkDirty[(GUEST_NUM_CHUNKS + 63) / 64]{};

	static bool s_guestWindowReady = false;

	static void EnsureFullMemory()
	{
		if (s_guestWindowReady)
			return;
		if (emscripten_get_heap_size() < WASM_INITIAL_MEMORY)
		{
			if (!emscripten_resize_heap(WASM_INITIAL_MEMORY))
			{
				fprintf(stderr, "[MemMapper] FATAL: unable to grow wasm memory to 2.31GB\n");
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
			// Memory inside the 4 GB reservation starts guaranteed zeroed by WebAssembly spec.
			// Track 64 KiB chunks that have been allocated before: skip memset(0) on virgin chunks
			// so untouched OS pages stay uncommitted in physical RAM; zero only previously-used chunks.
			if (baseAddr && size > 0 && IsInGuestWindow(baseAddr))
			{
				uintptr_t start = (uintptr_t)baseAddr;
				uintptr_t end = start + size;
				if (end < start || end > WASM_MAX_MEMORY)
					end = WASM_MAX_MEMORY;
				// Grow wasm linear memory to 4 GiB on demand if a title maps optional high ranges (e.g. OVERLAY_AREA)
				if (end > emscripten_get_heap_size())
				{
					if (!emscripten_resize_heap(WASM_MAX_MEMORY))
					{
						fprintf(stderr, "[MemMapper] FATAL: unable to grow wasm memory for guest range 0x%08x..0x%08x\n", (unsigned)start, (unsigned)end);
						abort();
					}
				}
				size_t firstChunk = (start - HOST_HEAP_LIMIT) >> GUEST_CHUNK_SHIFT;
				size_t lastChunk = (end - 1 - HOST_HEAP_LIMIT) >> GUEST_CHUNK_SHIFT;
				for (size_t c = firstChunk; c <= lastChunk; c++)
				{
					uint64 mask = 1ull << (c & 63);
					uint64 prev = s_guestChunkDirty[c >> 6].fetch_or(mask, std::memory_order_acq_rel);
					if (prev & mask)
					{
						uintptr_t cStart = HOST_HEAP_LIMIT + (c << GUEST_CHUNK_SHIFT);
						uintptr_t cEnd = cStart + GUEST_CHUNK_SIZE;
						uintptr_t zStart = std::max(start, cStart);
						uintptr_t zEnd = std::min(end, cEnd);
						if (zEnd > zStart)
							memset((void*)zStart, 0, zEnd - zStart);
					}
				}
			}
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
			// Do NOT memset(0) on free (that would page-fault untouched pages just to release them).
			// Chunks remain marked in s_guestChunkDirty and will be zeroed lazily if re-allocated.
			return;
		}
		free(baseAddr);
	}
}; // namespace MemMapper
