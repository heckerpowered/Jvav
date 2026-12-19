#include "system.h"

_Noreturn void jvav_rt_abort(void) {
#if defined(__clang__) || defined(__GNUC__)
    __builtin_trap();
#else
    for (;;) {}
#endif
}

#if JVAV_HEAP_BYTES == 0
// Literal objects and their views need no dynamic storage. Keep the same
// failure policy as an exhausted arena without reserving any arena storage.
void* jvav_rt_map(size_t bytes) {
    (void)bytes;
    jvav_rt_abort();
}

void jvav_rt_unmap(void* address, size_t bytes) {
    (void)address;
    (void)bytes;
    jvav_rt_abort();
}
#else
// No startup routine is required beyond zero-initializing static storage.
// Large objects need consecutive blocks. Releasing a mapping makes its entire
// run available again, including to requests of a different size.
enum { block_bytes = 4096 };
_Static_assert(JVAV_HEAP_BYTES > 0 && JVAV_HEAP_BYTES % block_bytes == 0,
               "MAMBA_FREESTANDING_HEAP_BYTES must be a positive multiple of 4096");

_Static_assert(block_bytes % _Alignof(max_align_t) == 0, "Block boundaries must preserve alignment");
_Alignas(max_align_t) static unsigned char heap[JVAV_HEAP_BYTES];
static unsigned char occupied[JVAV_HEAP_BYTES / block_bytes];

static size_t blocks_for(size_t bytes) {
    if (!bytes || bytes > sizeof(heap)) jvav_rt_abort();
    return 1 + (bytes - 1) / block_bytes;
}

void* jvav_rt_map(size_t bytes) {
    const size_t needed = blocks_for(bytes);
    size_t run = 0;
    for (size_t i = 0; i < sizeof(occupied); ++i) {
        if (occupied[i]) {
            run = 0;
            continue;
        }
        if (++run != needed) continue;
        const size_t first = i + 1 - needed;
        for (size_t j = first; j <= i; ++j) occupied[j] = 1;
        return heap + first * block_bytes;
    }
    jvav_rt_abort();
}

void jvav_rt_unmap(void* address, size_t bytes) {
    const size_t first = ((unsigned char*)address - heap) / block_bytes;
    const size_t count = blocks_for(bytes);
    for (size_t i = 0; i < count; ++i) occupied[first + i] = 0;
}
#endif
