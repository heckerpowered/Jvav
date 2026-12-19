#include <stdint.h>

extern uint64_t scalable_add(uintptr_t, uintptr_t, uintptr_t);
extern uint64_t streaming_length(void);
extern void checked_product(uintptr_t, uintptr_t, uintptr_t, uint32_t);

static int check_sum(unsigned bytes) {
    uint32_t a[64], b[64], result[66];
    for (unsigned i = 0; i < 64; ++i) {
        a[i] = 511 * i + 0xffff0000u;
        b[i] = 17 * i - 97;
    }
    for (unsigned i = 0; i < 66; ++i) result[i] = 0xdeadbeef;
    if (scalable_add((uintptr_t)(result + 1), (uintptr_t)a, (uintptr_t)b) != bytes) return 1;
    if (result[0] != 0xdeadbeef) return 2;
    for (unsigned i = 0; i < bytes / 4; ++i) {
        if (result[i + 1] != a[i] + b[i]) return 3;
    }
    for (unsigned i = bytes / 4 + 1; i < 66; ++i) {
        if (result[i] != 0xdeadbeef) return 4;
    }
    return 0;
}

static int check_matrix(unsigned bytes) {
    if (streaming_length() != bytes) return 5;
    const unsigned lanes = bytes / 4;
    float a[64], b[64], result[66];
    for (unsigned i = 0; i < lanes; ++i) {
        a[i] = (float)i + 1.5f;
        b[i] = (float)i - 15.0f;
    }
    for (unsigned row = 0; row <= lanes; ++row) {
        for (unsigned i = 0; i < 66; ++i) result[i] = -4096.0f;
        checked_product((uintptr_t)(result + 1), (uintptr_t)a, (uintptr_t)b, row);
        uint64_t state;
        __asm__ volatile("mrs %0, svcr" : "=r"(state));
        if (state & 3) return 6;
        if (result[0] != -4096.0f || result[lanes + 1] != -4096.0f) return 7;
        for (unsigned i = 0; i < lanes; ++i) {
            if (result[i + 1] != a[row % lanes] * b[i]) return 16;
        }
    }
    return 0;
}

int verify(void) {
    // Vary the two lengths independently so mixing VL and SVL is observable.
    for (uint64_t scale = 1; scale <= 16; scale *= 2) {
        const uint64_t streaming = 16 / scale;
        __asm__ volatile("msr zcr_el1, %0\nmsr smcr_el1, %1\nisb" : : "r"(scale - 1), "r"(streaming - 1) : "memory");
        const int sum = check_sum(scale * 16);
        if (sum) return sum;
        const int matrix = check_matrix(streaming * 16);
        if (matrix) return matrix;
    }
    return 0;
}
