// Include before system headers. All durations are process CPU time, in ns.
#ifndef JVAV_CRYPTO_BENCHMARK_TIMING_H
#define JVAV_CRYPTO_BENCHMARK_TIMING_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include <openssl/err.h>
#include <openssl/evp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifndef PAIRS
#define PAIRS 12
#endif
#if PAIRS < 2 || PAIRS % 2
#error "Use a positive, even number of timing pairs"
#endif

typedef unsigned char byte;
typedef void (*benchmark_batch)(const void *input, bool jvav, byte *out, unsigned calls);
typedef void (*benchmark_validation)(const void *input, bool jvav, const byte *out);

static inline void benchmark_fail(const char *file, int line, const char *condition) {
    fprintf(stderr, "%s line %d failed: %s\n", file, line, condition);
    ERR_print_errors_fp(stderr);
    exit(EXIT_FAILURE);
}

#define check(condition) do { if (!(condition)) benchmark_fail(__FILE__, __LINE__, #condition); } while (0)
#define countof(array) (sizeof(array) / sizeof((array)[0]))

static inline void benchmark_header(void) {
    fprintf(stderr, "%s\n", OpenSSL_version(OPENSSL_VERSION));
    puts("suite,operation,message_bytes,pair,first,jvav_calls,jvav_ns,openssl_calls,openssl_ns");
}

static inline uint64_t benchmark_cpu_ns(void) {
    struct timespec time;
    check(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &time) == 0);
    return (uint64_t)time.tv_sec * 1000000000 + time.tv_nsec;
}

static inline uint64_t benchmark_time(benchmark_batch run, const void *input, bool jvav, byte *out, unsigned calls) {
    uint64_t start = benchmark_cpu_ns();
    run(input, jvav, out, calls);
    return benchmark_cpu_ns() - start;
}

// Use a measurable calibration interval even for sub-microsecond calls.
static inline unsigned benchmark_calibrate(benchmark_batch run, const void *input, bool jvav, byte *out, const char *suite) {
    unsigned calls = 1;
    uint64_t elapsed = benchmark_time(run, input, jvav, out, calls);
    while (elapsed < 250000 && calls < 1048576) {
        calls *= 2;
        elapsed = benchmark_time(run, input, jvav, out, calls);
    }
    check(elapsed >= 250000);
    unsigned target_ms = !strcmp(suite, "digests") ? 12 : !strcmp(suite, "records") ? 15 : 25;
    return 1 + (uint64_t)calls * target_ms * 1000000 / elapsed;
}

// The callback owns the inner loop and must check the status of every operation.
// A zero fixed_calls selects independent calibration. Use a fixed batch size for
// rotating fixtures so both implementations see every input in the same order.
// A validator replaces byte equality for randomized outputs. It runs outside
// the timer after warmup and each measured batch, and must fail on any mismatch.
static inline void compare_checked(const char *suite, const char *name, size_t bytes, benchmark_batch run, const void *input, size_t result_size, unsigned fixed_calls, benchmark_validation validate) {
    check(*suite && !strpbrk(suite, ",\"\r\n") && *name && !strpbrk(name, ",\"\r\n"));
    byte *reference = calloc(result_size ? result_size : 1, 1);
    byte *output = malloc(result_size ? result_size : 1);
    check(reference && output);
    unsigned warmup = fixed_calls ? fixed_calls : 1;
    if (!validate) run(input, false, reference, warmup);
    unsigned calls[2];
    for (int i = 0; i < 2; i++) {
        memset(output, 0xa5, result_size);
        run(input, i == 0, output, warmup);
        if (validate) validate(input, i == 0, output);
        else check(memcmp(output, reference, result_size) == 0);
        calls[i] = fixed_calls ? fixed_calls : benchmark_calibrate(run, input, i == 0, output, suite);
    }
    for (unsigned pair = 0; pair < PAIRS; pair++) {
        uint64_t elapsed[2];
        for (int j = 0; j < 2; j++) {
            int i = (pair + j) % 2;
            memset(output, 0xa5, result_size);
            elapsed[i] = benchmark_time(run, input, i == 0, output, calls[i]);
            check(elapsed[i] > 0);
            if (validate) validate(input, i == 0, output);
            else check(memcmp(output, reference, result_size) == 0);
        }
        printf("%s,%s,%zu,%u,%s,%u,%llu,%u,%llu\n", suite, name, bytes, pair, pair % 2 ? "openssl" : "jvav", calls[0], (unsigned long long)elapsed[0], calls[1], (unsigned long long)elapsed[1]);
    }
    check(fflush(stdout) == 0);
    free(output);
    free(reference);
}

static inline void compare(const char *suite, const char *name, size_t bytes, benchmark_batch run, const void *input, size_t result_size, unsigned fixed_calls) {
    compare_checked(suite, name, bytes, run, input, result_size, fixed_calls, NULL);
}

#endif
