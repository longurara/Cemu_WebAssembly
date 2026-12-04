#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <thread>
#include <emscripten/heap.h>
static uint8_t* memory_base = (uint8_t*)0xB0000000u;
int main(){
  printf("heap size before %zu\n", emscripten_get_heap_size());
  if(!emscripten_resize_heap(0xFFFF0000u)) { printf("resize failed\n"); return 1; }
  printf("heap size after %zu\n", emscripten_get_heap_size());
  volatile uint32_t ga = 0x10000000; // MEM2
  uint8_t* p = memory_base + ga; // wraps to 0xC0000000
  *(uint32_t*)p = 0x12345678;
  printf("host=%p val=%x back=%08x\n", p, *(uint32_t*)p, (uint32_t)(p - memory_base));
  uint8_t* q = memory_base + (uint32_t)0xF4000000; // MEM1 -> 0xA4000000
  std::thread t([&]{ *(uint32_t*)q = 42; });
  t.join();
  printf("thread write %u at %p\n", *(uint32_t*)q, q);
  void* m = malloc(64<<20); printf("malloc %p\n", m);
}
