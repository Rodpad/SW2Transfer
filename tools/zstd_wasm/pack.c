// zstd for the web page: packs a piece of an upload into the blocks the Switch
// takes (see Pump::recvZstd in source/net.cpp). Built by build.sh into
// romfs/web/zstd.wasm; no C library, so the few functions zstd needs are here.
#define ZSTD_STATIC_LINKING_ONLY
#include "../../third_party/zstd/zstd.h"
#include <stddef.h>
#include <stdint.h>

extern unsigned char __heap_base;
static size_t brk_;
// Memory is only ever taken (the compressor once, the two buffers when they grow), never given back.
void* malloc(size_t n) {
  if (!brk_) brk_ = (size_t)&__heap_base;
  size_t p = (brk_ + 15) & ~(size_t)15, end = p + n;
  if (end < p) return 0;
  size_t have = __builtin_wasm_memory_size(0) << 16;
  if (end > have && __builtin_wasm_memory_grow(0, (end - have + 65535) >> 16) == (size_t)-1) return 0;
  brk_ = end;
  return (void*)p;
}
void* calloc(size_t a, size_t b) {
  if (b && a > (size_t)-1 / b) return 0;
  void* p = malloc(a * b);
  if (p) __builtin_memset(p, 0, a * b);
  return p;
}
void free(void* p) { (void)p; }
void* memcpy(void* d, const void* s, size_t n) { return __builtin_memcpy(d, s, n); }
void* memmove(void* d, const void* s, size_t n) { return __builtin_memmove(d, s, n); }
void* memset(void* d, int c, size_t n) { return __builtin_memset(d, c, n); }
int memcmp(const void* a, const void* b, size_t n) {
  const unsigned char *x = a, *y = b;
  for (; n; n--, x++, y++) if (*x != *y) return *x - *y;
  return 0;
}

static ZSTD_CCtx* cctx;
static unsigned char *src, *dst;
static size_t srcCap, dstCap;

#define EXPORT(name) __attribute__((export_name(#name)))

// Room for a piece of n bytes in blocks of `block`: where to put it, or 0 when there is no memory.
EXPORT(room) unsigned char* room(size_t n, size_t block) {
  if (!block) return 0;
  size_t out = n + 8 * (n / block + 1);
  if (n > srcCap) { src = malloc(n); srcCap = src ? n : 0; }
  if (out > dstCap) { dst = malloc(out); dstCap = dst ? out : 0; }
  if (!cctx) cctx = ZSTD_createCCtx();
  return src && dst && cctx ? src : 0;
}
EXPORT(out) unsigned char* out(void) { return dst; }

static void u32(unsigned char* p, uint32_t v) { p[0] = v; p[1] = v >> 8; p[2] = v >> 16; p[3] = v >> 24; }

// Packs the n bytes at room(): each block is compressed on its own, or kept as
// it is when that is not at least 3% smaller, behind 8 bytes: stored length
// (bit 31: not compressed), original length. Returns the packed length, 0 on failure.
EXPORT(pack) size_t pack(size_t n, size_t block, int level) {
  if (!cctx || n > srcCap || !block || block > 0x7fffffffu) return 0;
  size_t o = 0;
  for (size_t off = 0; off < n; off += block) {
    size_t len = n - off < block ? n - off : block;
    if (o + 8 + len > dstCap) return 0;
    size_t lim = len - len * 3 / 100;  // only worth it below this
    size_t z = lim > 1 ? ZSTD_compressCCtx(cctx, dst + o + 8, lim - 1, src + off, len, level) : 0;
    if (z && !ZSTD_isError(z)) { u32(dst + o, (uint32_t)z); }
    else { z = len; __builtin_memcpy(dst + o + 8, src + off, len); u32(dst + o, (uint32_t)len | 0x80000000u); }
    u32(dst + o + 4, (uint32_t)len);
    o += 8 + z;
  }
  return o;
}
