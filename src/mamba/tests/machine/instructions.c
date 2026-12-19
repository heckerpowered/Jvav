#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

extern int64_t pick(int64_t, int64_t, int32_t);
extern int32_t array_sum(int32_t, int32_t);
extern int64_t signed_remainder(int64_t, int64_t);
extern uint32_t unsigned_quotient(uint32_t, uint32_t);
extern uint32_t shifted_sum(uint32_t, uint32_t);
extern int64_t maximum(int64_t, int64_t);
extern uint32_t minimum(uint32_t, uint32_t);
extern int32_t guarded_divide(int32_t, int32_t);
extern double negate(double);
extern int32_t comparisons(double, double);
extern uint64_t pair_sum(uintptr_t, uint64_t);
extern void pair_copy(uintptr_t, uintptr_t);
extern uint64_t load_words(uintptr_t);
extern uint64_t increment(uintptr_t, uint64_t);
extern uint64_t increment_lse(uintptr_t, uint64_t);
extern uint64_t exchange_pair(uintptr_t, uint64_t, uint64_t, uint64_t, uint64_t);
extern uint32_t exclusive_store(uintptr_t, uint64_t);
extern double floating(double, double, int32_t);
extern void add_lanes(uintptr_t, uintptr_t, uintptr_t);
extern void barriers(void);
extern void fence_for(int32_t);

static uint64_t counter;
static uint64_t (*add)(uintptr_t, uint64_t);

static void *worker(void *unused) {
    (void)unused;
    for (int i = 0; i < 25000; ++i) add((uintptr_t)&counter, 1);
    return NULL;
}

static void check_atomic(uint64_t (*operation)(uintptr_t, uint64_t)) {
    add = operation;
    counter = 11;
    assert(add((uintptr_t)&counter, 7) == 11);
    pthread_t threads[4];
    for (int i = 0; i < 4; ++i) assert(pthread_create(&threads[i], NULL, worker, NULL) == 0);
    for (int i = 0; i < 4; ++i) assert(pthread_join(threads[i], NULL) == 0);
    assert(counter == 100018);
}

static void check_arithmetic(void) {
    assert(pick(5000000007, -6000000009, 2) == 11000000016);
    assert(pick(1, 2, -1) == 0);
    assert(pick(1, 2, 4) == 0);
    assert(array_sum(-5, 22) == 34);
    assert(signed_remainder(INT64_MIN, -1) == 0);
    assert(signed_remainder(-17, 5) == -2);
    assert(unsigned_quotient(UINT32_MAX, 13) == UINT32_MAX / 13);
    assert(shifted_sum(7, 13) == 7u + (13u << 27));
    assert(maximum(INT64_MIN, 17) == 17);
    assert(maximum(9, -1) == 9);
    assert(minimum(5, UINT32_MAX) == 5);
    assert(minimum(0x80000000u, 7) == 7);
    assert(guarded_divide(17, 0) == 0);
    assert(guarded_divide(-17, 3) == -5);
    assert(signbit(negate(0.0)) && !signbit(negate(-0.0)));
    const double samples[] = {-INFINITY, -1.5, -0.0, 0.0, 3.5, INFINITY, NAN};
    for (unsigned i = 0; i < sizeof(samples) / sizeof(*samples); ++i) {
        for (unsigned j = 0; j < sizeof(samples) / sizeof(*samples); ++j) {
            const double a = samples[i], b = samples[j];
            const int flags = (a == b) | ((a != b) << 1) | ((a < b) << 2) | ((a <= b) << 3) | ((a > b) << 4) | ((a >= b) << 5);
            assert(comparisons(a, b) == flags);
        }
    }
}

int main(int argc, char **argv) {
    if (argc == 2) {
        if (!strcmp(argv[1], "zero")) return (int)signed_remainder(7, 0);
        return 1;
    }
    check_arithmetic();
    _Alignas(16) uint64_t values[] = {15, 31, 63, 127};
    uint64_t pair[2];
    const uintptr_t address = (uintptr_t)values;
    assert(pair_sum(address, 0) == 109);
    assert(pair_sum(address, 1) == 173);
    assert(load_words(address) == 205);
    pair_copy((uintptr_t)pair, address);
    assert(pair[0] == 31 && pair[1] == 15);
    for (int tries = 0; exclusive_store(address, 99) != 0; ++tries) assert(tries < 100);
    assert(values[0] == 99);
    check_atomic(increment);
#ifdef TEST_LSE
    check_atomic(increment_lse);
    assert(exchange_pair(address, 99, 31, 7, 8) == (99 ^ 31));
    assert(values[0] == 7 && values[1] == 8);
    assert(exchange_pair(address, 1, 2, 3, 4) == (7 ^ 8));
    assert(values[0] == 7 && values[1] == 8);
#endif
    for (int i = -100; i < 100; ++i) {
        double a = i + 0.5, b = 1.25;
        assert(floating(a, b, i) == (a * b + i) / (a - b));
    }
    uint32_t left[] = {1, 2, UINT32_MAX, 4};
    uint32_t right[] = {10, 20, 1, 40};
    uint32_t result[4];
    add_lanes((uintptr_t)result, (uintptr_t)left, (uintptr_t)right);
    for (int i = 0; i < 4; ++i) assert(result[i] == left[i] + right[i]);
    barriers();
    for (int order = 0; order < 3; ++order) fence_for(order);
    puts("AArch64 memory, atomic, floating-point, NEON and barrier calls passed");
}
