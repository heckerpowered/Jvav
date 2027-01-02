#include "timing.h"
#include <openssl/core_names.h>
#include <openssl/kdf.h>

// Requires OpenSSL 3.2 or later with the Argon2id provider enabled.
// Public fixture bytes only, one worker on both sides even for four lanes.
extern int run_argon2_managed(byte *out, const byte *password, const byte *salt, uint32_t memory_kib, uint32_t iterations, uint32_t lanes);

struct derivation {
    EVP_KDF *algorithm;
    uint32_t memory_kib, iterations, lanes;
};

static void derive(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct derivation *kdf = input;
    byte password[32], salt[16];
    for (unsigned i = 0; i < sizeof password; i++) password[i] = (byte)i;
    for (unsigned i = 0; i < sizeof salt; i++) salt[i] = (byte)(128 + i);
    if (jvav) {
        for (unsigned i = 0; i < calls; i++)
            check(run_argon2_managed(out, password, salt, kdf->memory_kib, kdf->iterations, kdf->lanes));
        return;
    }
    uint32_t m = kdf->memory_kib, t = kdf->iterations, lanes = kdf->lanes, threads = 1;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_octet_string(OSSL_KDF_PARAM_PASSWORD, password, sizeof password),
        OSSL_PARAM_octet_string(OSSL_KDF_PARAM_SALT, salt, sizeof salt),
        OSSL_PARAM_uint32(OSSL_KDF_PARAM_ARGON2_MEMCOST, &m),
        OSSL_PARAM_uint32(OSSL_KDF_PARAM_ITER, &t),
        OSSL_PARAM_uint32(OSSL_KDF_PARAM_ARGON2_LANES, &lanes),
        OSSL_PARAM_uint32(OSSL_KDF_PARAM_THREADS, &threads),
        OSSL_PARAM_END
    };
    for (unsigned i = 0; i < calls; i++) {
        EVP_KDF_CTX *ctx = EVP_KDF_CTX_new(kdf->algorithm);
        check(ctx && EVP_KDF_derive(ctx, out, 32, parameters) == 1);
        EVP_KDF_CTX_free(ctx);
    }
}

int main(void) {
    EVP_KDF *algorithm = EVP_KDF_fetch(NULL, "ARGON2ID", NULL);
    check(algorithm);
    const struct derivation cases[] = {
        {algorithm, 1024, 3, 1},
        {algorithm, 65536, 3, 1},
        {algorithm, 65536, 3, 4}
    };
    benchmark_header();
    for (size_t i = 0; i < countof(cases); i++) {
        const struct derivation *kdf = &cases[i];
        char name[80];
        snprintf(name, sizeof name, "Argon2id-m%uKiB-t%u-p%u", kdf->memory_kib, kdf->iterations, kdf->lanes);
        compare("single", name, 32, derive, kdf, 32, 0);
    }
    EVP_KDF_free(algorithm);
    return 0;
}
