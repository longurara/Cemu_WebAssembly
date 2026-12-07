// Minimal standalone WebAssembly Zstandard block decompressor for reading
// ZArchive (.wua) metadata (meta.xml, app.xml, iconTex.tga) in the Web Shell.
// Built without pthreads/WasmFS so it instantiates in <5 ms with zero imports.
#define ZSTD_STATIC_LINKING_ONLY
#include <stddef.h>
#include <stdint.h>
#include <zstd.h>

#define WUA_BLOCK_SIZE (64u * 1024u)
#define DCTX_WORKSPACE_SIZE (256u * 1024u)

static uint8_t s_inBuf[WUA_BLOCK_SIZE];
static uint8_t s_outBuf[WUA_BLOCK_SIZE];
static _Alignas(8) uint8_t s_dctxBuf[DCTX_WORKSPACE_SIZE];
static ZSTD_DCtx* s_dctx = NULL;

__attribute__((export_name("zstd_in_buf")))
uint8_t* zstd_in_buf(void) {
  return s_inBuf;
}

__attribute__((export_name("zstd_out_buf")))
uint8_t* zstd_out_buf(void) {
  return s_outBuf;
}

__attribute__((export_name("zstd_decompress_block")))
uint32_t zstd_decompress_block(uint32_t srcSize, uint32_t dstCapacity) {
  if (srcSize == 0 || srcSize > WUA_BLOCK_SIZE || dstCapacity == 0 || dstCapacity > WUA_BLOCK_SIZE)
    return 0xFFFFFFFFu;
  if (!s_dctx) {
    s_dctx = ZSTD_initStaticDCtx(s_dctxBuf, sizeof(s_dctxBuf));
    if (!s_dctx)
      return 0xFFFFFFFFu;
  }
  size_t r = ZSTD_decompressDCtx(s_dctx, s_outBuf, dstCapacity, s_inBuf, srcSize);
  if (ZSTD_isError(r))
    return 0xFFFFFFFFu;
  return (uint32_t)r;
}
