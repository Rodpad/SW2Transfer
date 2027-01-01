#include "loan.h"

#include <stdlib.h>
#include <switch.h>

#include "trace.h"

#define PAGE_SIZE_BYTES 0x1000u
#define HEAP_STEP_BYTES 0x200000ull  // svcSetHeapSize only accepts multiples of it.

/* The end of malloc's part of the heap, set once by libounce. */
extern char* fake_heap_end;

/* Not NULL while the heap is grown. */
static char* g_grown_part;

/* Returns the size of malloc's part of the heap, or 0 when the heap cannot grow
 * right after it. */
static u64 findGrowableHeap(void) {
    u64 start = 0;
    if (envHasHeapOverride() ||
        R_FAILED(svcGetInfo(&start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0))) {
        return 0;
    }
    const u64 end = (uintptr_t)fake_heap_end;
    MemoryInfo last;
    MemoryInfo next;
    u32 page_info;
    if (end <= start || (end - start) % HEAP_STEP_BYTES != 0 ||
        R_FAILED(svcQueryMemory(&last, &page_info, end - 1)) ||
        R_FAILED(svcQueryMemory(&next, &page_info, end)) ||
        (last.type & 0xFF) != MemType_Heap || (next.type & 0xFF) != MemType_Unmapped) {
        return 0;
    }
    return end - start;
}

static void* growHeap(size_t size) {
    const u64 malloc_size = findGrowableHeap();
    if (malloc_size == 0) {
        return NULL;
    }
    const u64 growth = (size + HEAP_STEP_BYTES - 1) / HEAP_STEP_BYTES * HEAP_STEP_BYTES;
    void* start = NULL;
    const Result rc = svcSetHeapSize(&start, malloc_size + growth);
    if (R_FAILED(rc)) {
        TRACE("notify: grow heap failed rc=0x%08x", (unsigned)rc);
        return NULL;
    }
    g_grown_part = (char*)start + malloc_size;
    return g_grown_part;
}

void* loanOpen(size_t size) {
    void* memory = growHeap(size);
    if (memory == NULL) {
        memory = aligned_alloc(PAGE_SIZE_BYTES,
                               (size + PAGE_SIZE_BYTES - 1) / PAGE_SIZE_BYTES * PAGE_SIZE_BYTES);
    }
    TRACE("notify: %u KiB from %s", (unsigned)(size / 1024),
          memory == g_grown_part ? "the console" : "malloc");
    return memory;
}

void loanClose(void* memory) {
    if (memory == NULL || memory != g_grown_part) {
        free(memory);
        return;
    }
    u64 start = 0;
    Result rc = svcGetInfo(&start, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    if (R_SUCCEEDED(rc)) {
        void* unused;
        rc = svcSetHeapSize(&unused, (uintptr_t)g_grown_part - start);
    }
    if (R_FAILED(rc)) {
        // findGrowableHeap then refuses to grow it again.
        logLine("notify: shrink heap failed rc=0x%08x", (unsigned)rc);
    }
    g_grown_part = NULL;
}
