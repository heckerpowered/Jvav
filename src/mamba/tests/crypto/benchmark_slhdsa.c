// Synthetic FIPS 205 fixtures. Both signers use deterministic pure SLH-DSA,
// the same binary context and the same preloaded key and message.
#include "benchmark/timing.h"
#include <openssl/core_names.h>
#include <openssl/params.h>

#ifndef OSSL_PKEY_PARAM_SLH_DSA_SEED
#error "OpenSSL 3.5 or later with SLH-DSA support is required"
#endif

extern int run_slhdsa_keygen(byte *, size_t, byte *, size_t, const byte *, size_t, int);
extern int run_slhdsa_sign(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int, int);
extern int run_slhdsa_verify(const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int, int);

struct profile {
    const char *name;
    int algorithm;
    size_t n, signature_bytes;
};

static const struct profile profiles[] = {
    {"SLH-DSA-SHA2-128f", 1, 16, 17088},
    {"SLH-DSA-SHA2-128s", 0, 16, 7856},
    {"SLH-DSA-SHAKE-128f", 7, 16, 17088},
    {"SLH-DSA-SHAKE-128s", 6, 16, 7856},
#ifdef SLH_DSA_ALL
    {"SLH-DSA-SHA2-192f", 3, 24, 35664},
    {"SLH-DSA-SHA2-192s", 2, 24, 16224},
    {"SLH-DSA-SHAKE-192f", 9, 24, 35664},
    {"SLH-DSA-SHAKE-192s", 8, 24, 16224},
    {"SLH-DSA-SHA2-256f", 5, 32, 49856},
    {"SLH-DSA-SHA2-256s", 4, 32, 29792},
    {"SLH-DSA-SHAKE-256f", 11, 32, 49856},
    {"SLH-DSA-SHAKE-256s", 10, 32, 29792},
#endif
};

struct fixture {
    const struct profile *profile;
    byte seed[96], keys[192], message[512], signature[49856];
    EVP_PKEY *key;
    EVP_MD_CTX *ctx;
};

static byte context[] = {0x4a, 0, 0x76, 0xff};

static EVP_PKEY *openssl_keygen(const struct profile *p, const byte *seed, byte *keys) {
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_SLH_DSA_SEED, (void *)seed, 3 * p->n),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, p->name, NULL);
    EVP_PKEY *key = NULL;
    check(ctx && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_CTX_set_params(ctx, params) == 1);
    check(EVP_PKEY_generate(ctx, &key) == 1);
    size_t size;
    check(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, keys, 2 * p->n, &size) == 1 && size == 2 * p->n);
    check(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PRIV_KEY, keys + 2 * p->n, 4 * p->n, &size) == 1 && size == 4 * p->n);
    EVP_PKEY_CTX_free(ctx);
    return key;
}

static void keygen(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct fixture *f = input;
    const struct profile *p = f->profile;
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) check(run_slhdsa_keygen(out, 2 * p->n, out + 2 * p->n, 4 * p->n, f->seed, 3 * p->n, p->algorithm) == 1);
        else EVP_PKEY_free(openssl_keygen(p, f->seed, out));
    }
}

static void sign_message(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct fixture *f = input;
    const struct profile *p = f->profile;
    int deterministic = 1;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING, context, sizeof context),
        OSSL_PARAM_construct_int(OSSL_SIGNATURE_PARAM_DETERMINISTIC, &deterministic),
        OSSL_PARAM_construct_end()
    };
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) {
            check(run_slhdsa_sign(out, p->signature_bytes, f->keys + 2 * p->n, 4 * p->n, f->message, sizeof f->message, context, sizeof context, NULL, 0, p->algorithm, 0) == 1);
        } else {
            size_t size = p->signature_bytes;
            check(EVP_DigestSignInit_ex(f->ctx, NULL, NULL, NULL, NULL, f->key, params) == 1);
            check(EVP_DigestSign(f->ctx, out, &size, f->message, sizeof f->message) == 1 && size == p->signature_bytes);
        }
    }
}

static void verify_message(const void *input, bool jvav, byte *out, unsigned calls) {
    (void)out;
    const struct fixture *f = input;
    const struct profile *p = f->profile;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_CONTEXT_STRING, context, sizeof context),
        OSSL_PARAM_construct_end()
    };
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) {
            check(run_slhdsa_verify(f->signature, p->signature_bytes, f->keys, 2 * p->n, f->message, sizeof f->message, context, sizeof context, p->algorithm, 0) == 1);
        } else {
            check(EVP_DigestVerifyInit_ex(f->ctx, NULL, NULL, NULL, NULL, f->key, params) == 1);
            check(EVP_DigestVerify(f->ctx, f->signature, p->signature_bytes, f->message, sizeof f->message) == 1);
        }
    }
}

int main(void) {
    benchmark_header();
    for (size_t i = 0; i < countof(profiles); i++) {
        const struct profile *p = &profiles[i];
        struct fixture f = {.profile = p};
        for (size_t j = 0; j < sizeof f.seed; j++) f.seed[j] = (byte)(j + 19 * p->algorithm);
        for (size_t j = 0; j < sizeof f.message; j++) f.message[j] = (byte)j;
        f.key = openssl_keygen(p, f.seed, f.keys);
        f.ctx = EVP_MD_CTX_new();
        check(f.ctx);
        sign_message(&f, false, f.signature, 1);
        char label[48];
        snprintf(label, sizeof label, "%s-keygen", p->name);
        compare("single", label, 0, keygen, &f, 6 * p->n, 0);
        snprintf(label, sizeof label, "%s-sign", p->name);
        compare("reuse", label, sizeof f.message, sign_message, &f, p->signature_bytes, 0);
        snprintf(label, sizeof label, "%s-verify", p->name);
        compare("reuse", label, sizeof f.message, verify_message, &f, 0, 0);
        EVP_MD_CTX_free(f.ctx);
        EVP_PKEY_free(f.key);
    }
    return 0;
}
