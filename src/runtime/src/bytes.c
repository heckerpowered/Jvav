#include <stddef.h>
#include <stdint.h>

// Compilers may emit these symbols even in freestanding mode. Keep the
// fallback loops from being lowered back into calls to themselves.
void* memcpy(void* destination, const void* source, size_t count) {
    volatile unsigned char* out = destination;
    const unsigned char* in = source;
    for (size_t i = 0; i < count; ++i) out[i] = in[i];
    return destination;
}

void* memmove(void* destination, const void* source, size_t count) {
    volatile unsigned char* out = destination;
    const unsigned char* in = source;
    if ((uintptr_t)destination < (uintptr_t)source) {
        for (size_t i = 0; i < count; ++i) out[i] = in[i];
    } else if (destination != source) {
        for (size_t i = count; i != 0; --i) out[i - 1] = in[i - 1];
    }
    return destination;
}

void* memset(void* destination, int byte, size_t count) {
    volatile unsigned char* out = destination;
    for (size_t i = 0; i < count; ++i) out[i] = (unsigned char)byte;
    return destination;
}

int memcmp(const void* left, const void* right, size_t count) {
    const volatile unsigned char* a = left;
    const volatile unsigned char* b = right;
    for (size_t i = 0; i < count; ++i) {
        const int difference = a[i] - b[i];
        if (difference) return difference;
    }
    return 0;
}
