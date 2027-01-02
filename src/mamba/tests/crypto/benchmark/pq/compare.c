// FIPS 203 and 204. The input seeds and per-operation entropy are public test
// data only. Both implementations consume the same sequence in every batch.
#include "timing.h"
#include <openssl/core_names.h>
#include <openssl/params.h>

extern int run_kem(byte *, size_t, byte *, size_t, const byte *, size_t, const byte *, size_t, int);
extern int dsa_keygen(byte *, size_t, byte *, size_t, const byte *);
extern int dsa_sign(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *);
extern int dsa_verify(const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t);

enum operation { keygen, encapsulate, decapsulate, sign_message, verify_message };
static const char *const names[] = {"keygen", "encapsulate", "decapsulate", "sign", "verify"};

struct parameters {
    const char *name;
    bool kem;
    size_t public_size, private_size, output_size;
};

static const struct parameters algorithms[] = {
    {"ML-KEM-512", true, 800, 1632, 768},
    {"ML-KEM-768", true, 1184, 2400, 1088},
    {"ML-KEM-1024", true, 1568, 3168, 1568},
    {"ML-DSA-44", false, 1312, 2560, 2420},
    {"ML-DSA-65", false, 1952, 4032, 3309},
    {"ML-DSA-87", false, 2592, 4896, 4627},
};

struct fixture {
    byte seed[64], entropy[32], message[512];
    byte pk[2592], sk[4896], output[4627], secret[32];
    EVP_PKEY *key;
    EVP_PKEY_CTX *kem;
    EVP_MD_CTX *dsa;
};

struct workload {
    const struct parameters *p;
    enum operation op;
    size_t result_size;
    struct fixture cases[32];
};

static EVP_PKEY *import_key(const struct parameters *p, struct fixture *f, enum operation op) {
    bool private_key = op == sign_message || op == decapsulate;
    OSSL_PARAM params[] = {
        private_key ? OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PRIV_KEY, f->sk, p->private_size)
                    : OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, f->pk, p->public_size),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, p->name, NULL);
    EVP_PKEY *key = NULL;
    check(ctx && EVP_PKEY_fromdata_init(ctx) == 1);
    check(EVP_PKEY_fromdata(ctx, &key, private_key ? EVP_PKEY_KEYPAIR : EVP_PKEY_PUBLIC_KEY, params) == 1);
    EVP_PKEY_CTX_free(ctx);
    return key;
}

static void generate_key(const struct parameters *p, struct fixture *f, byte *out) {
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_octet_string(p->kem ? OSSL_PKEY_PARAM_ML_KEM_SEED : OSSL_PKEY_PARAM_ML_DSA_SEED, f->seed, p->kem ? 64 : 32),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, p->name, NULL);
    EVP_PKEY *key = NULL;
    check(ctx && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_CTX_set_params(ctx, params) == 1);
    check(EVP_PKEY_generate(ctx, &key) == 1);
    size_t n;
    check(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PUB_KEY, out, p->public_size, &n) == 1 && n == p->public_size);
    check(EVP_PKEY_get_octet_string_param(key, OSSL_PKEY_PARAM_PRIV_KEY, out + n, p->private_size, &n) == 1 && n == p->private_size);
    EVP_PKEY_free(key);
    EVP_PKEY_CTX_free(ctx);
}

static void openssl_call(const struct parameters *p, struct fixture *f, enum operation op, byte *out) {
    if (op == keygen) {
        generate_key(p, f, out);
        return;
    }
    EVP_PKEY *key = f->key ? f->key : import_key(p, f, op);
    size_t n = p->output_size;
    if (p->kem) {
        EVP_PKEY_CTX *ctx = f->kem ? f->kem : EVP_PKEY_CTX_new_from_pkey(NULL, key, NULL);
        check(ctx);
        size_t secret_size = 32;
        if (op == encapsulate) {
            OSSL_PARAM params[] = {OSSL_PARAM_construct_octet_string(OSSL_KEM_PARAM_IKME, f->entropy, 32), OSSL_PARAM_construct_end()};
            check(EVP_PKEY_encapsulate_init(ctx, params) == 1);
            check(EVP_PKEY_encapsulate(ctx, out, &n, out + p->output_size, &secret_size) == 1 && n == p->output_size);
        } else {
            check(EVP_PKEY_decapsulate_init(ctx, NULL) == 1);
            check(EVP_PKEY_decapsulate(ctx, out, &secret_size, f->output, n) == 1);
        }
        check(secret_size == 32);
        if (!f->kem) EVP_PKEY_CTX_free(ctx);
    } else {
        EVP_MD_CTX *ctx = f->dsa ? f->dsa : EVP_MD_CTX_new();
        check(ctx);
        if (op == sign_message) {
            OSSL_PARAM params[] = {OSSL_PARAM_construct_octet_string(OSSL_SIGNATURE_PARAM_TEST_ENTROPY, f->entropy, 32), OSSL_PARAM_construct_end()};
            check(EVP_DigestSignInit_ex(ctx, NULL, NULL, NULL, NULL, key, params) == 1);
            check(EVP_DigestSign(ctx, out, &n, f->message, sizeof f->message) == 1 && n == p->output_size);
        } else {
            check(EVP_DigestVerifyInit_ex(ctx, NULL, NULL, NULL, NULL, key, NULL) == 1);
            check(EVP_DigestVerify(ctx, f->output, n, f->message, sizeof f->message) == 1);
        }
        if (!f->dsa) EVP_MD_CTX_free(ctx);
    }
    if (!f->key) EVP_PKEY_free(key);
}

static void jvav_call(const struct parameters *p, const struct fixture *f, enum operation op, byte *out) {
    switch (op) {
    case keygen:
        if (p->kem) check(run_kem(out, p->public_size, out + p->public_size, p->private_size, f->seed, 64, NULL, 0, 0) == 1);
        else check(dsa_keygen(out, p->public_size, out + p->public_size, p->private_size, f->seed) == 1);
        break;
    case encapsulate:
        check(run_kem(out, p->output_size, out + p->output_size, 32, f->pk, p->public_size, f->entropy, 32, 1) == 1);
        break;
    case decapsulate:
        check(run_kem(out, 32, NULL, 0, f->sk, p->private_size, f->output, p->output_size, 2) == 1);
        break;
    case sign_message:
        check(dsa_sign(out, p->output_size, f->sk, p->private_size, f->message, sizeof f->message, NULL, 0, f->entropy) == 1);
        break;
    case verify_message:
        check(dsa_verify(f->output, p->output_size, f->pk, p->public_size, f->message, sizeof f->message, NULL, 0) == 1);
        break;
    }
}

static void prepare(const struct parameters *p, struct fixture *f, byte index) {
    // Produce reproducible, distinct inputs without timing an RNG or choosing
    // a single ML-DSA signing replay with an atypical number of attempts.
    EVP_MD_CTX *xof = EVP_MD_CTX_new();
    byte bytes[sizeof f->seed + sizeof f->entropy + sizeof f->message];
    check(xof && EVP_DigestInit_ex(xof, EVP_shake256(), NULL) == 1);
    check(EVP_DigestUpdate(xof, p->name, strlen(p->name)) == 1 && EVP_DigestUpdate(xof, &index, 1) == 1);
    check(EVP_DigestFinalXOF(xof, bytes, sizeof bytes) == 1);
    EVP_MD_CTX_free(xof);
    memcpy(f->seed, bytes, sizeof f->seed);
    memcpy(f->entropy, bytes + sizeof f->seed, sizeof f->entropy);
    memcpy(f->message, bytes + sizeof f->seed + sizeof f->entropy, sizeof f->message);

    byte a[sizeof f->pk + sizeof f->sk], b[sizeof a];
    jvav_call(p, f, keygen, a);
    openssl_call(p, f, keygen, b);
    check(!memcmp(a, b, p->public_size + p->private_size));
    memcpy(f->pk, a, p->public_size);
    memcpy(f->sk, a + p->public_size, p->private_size);
    enum operation make = p->kem ? encapsulate : sign_message;
    enum operation use = p->kem ? decapsulate : verify_message;
    jvav_call(p, f, make, a);
    openssl_call(p, f, make, b);
    check(!memcmp(a, b, p->output_size + (p->kem ? 32 : 0)));
    if (p->kem) memcpy(f->secret, a + p->output_size, 32);
    memcpy(f->output, b, p->output_size);
    jvav_call(p, f, use, b);
    memcpy(f->output, a, p->output_size);
    openssl_call(p, f, use, a);
    if (p->kem) check(!memcmp(a, f->secret, 32) && !memcmp(b, f->secret, 32));
}

static void batch(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct workload *w = input;
    for (unsigned i = 0; i < calls; i++) {
        const struct fixture *f = &w->cases[i % countof(w->cases)];
        if (jvav) jvav_call(w->p, f, w->op, out);
        else openssl_call(w->p, (struct fixture *)f, w->op, out);
        out += w->result_size;
    }
}

static void measure(struct workload *w, enum operation op, bool reuse) {
    const struct parameters *p = w->p;
    w->op = op;
    w->result_size = op == keygen ? p->public_size + p->private_size : op == encapsulate ? p->output_size + 32 :
                     op == sign_message ? p->output_size : op == decapsulate ? 32 : 0;
    if (reuse) {
        for (size_t i = 0; i < countof(w->cases); i++) {
            struct fixture *f = &w->cases[i];
            f->key = import_key(p, f, op);
            if (p->kem) {
                f->kem = EVP_PKEY_CTX_new_from_pkey(NULL, f->key, NULL);
                check(f->kem);
            } else {
                f->dsa = EVP_MD_CTX_new();
                check(f->dsa);
            }
        }
    }
    unsigned calls = countof(w->cases) * (p->kem ? 16 : op == sign_message ? 1 : 4);
    size_t bytes = op == sign_message || op == verify_message ? sizeof w->cases[0].message : 0;
    char label[48];
    snprintf(label, sizeof label, "%s-%s", p->name, names[op]);
    compare(reuse ? "reuse" : "single", label, bytes, batch, w, calls * w->result_size, calls);
    if (reuse) {
        for (size_t i = 0; i < countof(w->cases); i++) {
            struct fixture *f = &w->cases[i];
            EVP_PKEY_CTX_free(f->kem);
            EVP_MD_CTX_free(f->dsa);
            EVP_PKEY_free(f->key);
            f->kem = NULL;
            f->dsa = NULL;
            f->key = NULL;
        }
    }
}

int main(void) {
    benchmark_header();
    for (size_t i = 0; i < countof(algorithms); i++) {
        struct workload *w = calloc(1, sizeof(*w));
        check(w);
        w->p = &algorithms[i];
        for (size_t j = 0; j < countof(w->cases); j++) prepare(w->p, &w->cases[j], (byte)j);
        fprintf(stderr, "%s passed %zu matched keypair and bidirectional interoperability checks\n", w->p->name, countof(w->cases));
        measure(w, keygen, false);
        for (int reuse = 0; reuse < 2; reuse++) {
            measure(w, w->p->kem ? encapsulate : sign_message, reuse);
            measure(w, w->p->kem ? decapsulate : verify_message, reuse);
        }
        free(w);
    }
    return 0;
}
