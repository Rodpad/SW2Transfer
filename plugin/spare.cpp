// After thousands of small files the plugin's free memory (about 1 MB) is in
// more than a thousand pieces, and none may be long enough for a listing, a
// reply or a request being read. Those are short-lived, so when the heap has
// no piece for one it is taken from here instead. (What is always needed, such
// as the transfer buffers, is taken at start; what can be sent in pieces, is.)
#include "spare.h"
#include <stdint.h>
#include <stdlib.h>
#include <mutex>
#include <new>

namespace {
const size_t PAGE = 4096, PAGES = 48;              // 192 KB
const size_t SMALLEST = 1024, LARGEST = 64 << 10;  // smaller ones may stay for long, and would fill it up
alignas(16) char area[PAGE * PAGES];
uint8_t runs[PAGES];   // at a block's first page: how many pages it has
bool taken[PAGES];
std::mutex mu;
int uses = 0;
size_t now = 0, most = 0;

#ifdef SW2_TEST_SPARE
size_t limit = SIZE_MAX;  // (tests) the heap has no piece longer than this
void* fromHeap(size_t n) { return n > limit ? nullptr : malloc(n); }
#else
void* fromHeap(size_t n) { return malloc(n); }
#endif

void* take(size_t n) noexcept {
  if (void* p = fromHeap(n ? n : 1)) return p;
  if (n < SMALLEST || n > LARGEST) return nullptr;
  const size_t want = (n + PAGE - 1) / PAGE;
  std::lock_guard<std::mutex> lk(mu);
  for (size_t i = 0, len = 0; i < PAGES; i++) {
    len = taken[i] ? 0 : len + 1;
    if (len < want) continue;
    const size_t first = i + 1 - want;
    for (size_t k = first; k <= i; k++) taken[k] = true;
    runs[first] = (uint8_t)want;
    uses++; now += want * PAGE;
    if (now > most) most = now;
    return area + first * PAGE;
  }
  return nullptr;
}
void give(void* p) noexcept {
  const uintptr_t a = (uintptr_t)p, b = (uintptr_t)area;
  if (a < b || a >= b + sizeof area) { free(p); return; }
  const size_t first = (a - b) / PAGE;
  std::lock_guard<std::mutex> lk(mu);
  for (size_t k = first; k < first + runs[first]; k++) taken[k] = false;
  now -= runs[first] * PAGE;
}
}  // namespace

namespace spare {
int used() { std::lock_guard<std::mutex> lk(mu); return uses; }
size_t peak() { std::lock_guard<std::mutex> lk(mu); return most; }
size_t largestFree() {
  for (size_t n = 1 << 20; n >= 1024; n /= 2) {
    void* volatile p = fromHeap(n);  // (volatile: or the compiler leaves the try out and answers 1 MB)
    if (p) { free(p); return n; }
  }
  return 0;
}
#ifdef SW2_TEST_SPARE
void testLimit(size_t n) { limit = n; }
#endif
}

void* operator new(size_t n) { if (void* p = take(n)) return p; throw std::bad_alloc(); }
void* operator new[](size_t n) { if (void* p = take(n)) return p; throw std::bad_alloc(); }
void* operator new(size_t n, const std::nothrow_t&) noexcept { return take(n); }
void* operator new[](size_t n, const std::nothrow_t&) noexcept { return take(n); }
void operator delete(void* p) noexcept { give(p); }
void operator delete[](void* p) noexcept { give(p); }
void operator delete(void* p, size_t) noexcept { give(p); }
void operator delete[](void* p, size_t) noexcept { give(p); }
void operator delete(void* p, const std::nothrow_t&) noexcept { give(p); }
void operator delete[](void* p, const std::nothrow_t&) noexcept { give(p); }
