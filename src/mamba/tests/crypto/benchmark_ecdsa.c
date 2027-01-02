// Compare deterministic signing of the same SHA-2 digests on both sides.
// Generate throwaway keys and prepare the OpenSSL contexts outside the timer.
#include "benchmark/timing.h"
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/evp.h>
#include <openssl/params.h>

#ifndef OSSL_SIGNATURE_PARAM_NONCE_TYPE
#error "Use an OpenSSL release with RFC 6979 ECDSA nonce-type support"
#endif

extern size_t run_ecdsa_digest(byte *, size_t, const byte *, size_t, const byte *, size_t);

enum { key_count = 64, max_signature = 139, stride = max_signature + 1 };

struct signing_input {
    byte scalar[66], digest[64];
    EVP_PKEY_CTX *ctx;
};

struct signing_batch {
    struct signing_input items[key_count];
    unsigned count, scalar_bytes, digest_bytes;
};

static void prepare(struct signing_input *item, const char *group, const EVP_MD *md, unsigned scalar_bytes, unsigned sequence) {
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "EC", group);
    BIGNUM *scalar = NULL;
    check(key && EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_PRIV_KEY, &scalar) == 1);
    check(BN_bn2binpad(scalar, item->scalar, (int)scalar_bytes) == (int)scalar_bytes);
    BN_clear_free(scalar);
    item->ctx = EVP_PKEY_CTX_new(key, NULL);
    EVP_PKEY_free(key);
    unsigned deterministic = 1;
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_SIGNATURE_PARAM_DIGEST, (char *)EVP_MD_get0_name(md), 0),
        OSSL_PARAM_construct_uint(OSSL_SIGNATURE_PARAM_NONCE_TYPE, &deterministic),
        OSSL_PARAM_construct_end()
    };
    check(item->ctx && EVP_PKEY_sign_init_ex(item->ctx, params) == 1);
    byte message[] = "Jvav ECDSA signing benchmark";
    message[sizeof(message) - 1] = (byte)sequence;
    check(EVP_Digest(message, sizeof(message), item->digest, NULL, md, NULL) == 1);
}

static void sign_batch(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct signing_batch *batch = input;
    for (unsigned i = 0; i < calls; i++) {
        unsigned index = i % batch->count;
        const struct signing_input *item = &batch->items[index];
        byte *record = out + index * stride;
        size_t n = max_signature;
        if (jvav) {
            n = run_ecdsa_digest(record + 1, n, item->scalar, batch->scalar_bytes, item->digest, batch->digest_bytes);
        } else {
            check(EVP_PKEY_sign(item->ctx, record + 1, &n, item->digest, batch->digest_bytes) == 1);
        }
        check(n > 0 && n <= max_signature);
        record[0] = (byte)n;
        memset(record + n + 1, 0, max_signature - n);
    }
}

int main(void) {
    const char *groups[] = {"prime256v1", "secp384r1", "secp521r1"};
    const char *names[] = {"P256-sign", "P384-sign", "P521-sign"};
    const EVP_MD *hashes[] = {EVP_sha256(), EVP_sha384(), EVP_sha512()};
    const unsigned sizes[] = {32, 48, 66};
    benchmark_header();
    for (unsigned i = 0; i < 3; i++) {
        struct signing_batch batch = {.count = 1, .scalar_bytes = sizes[i], .digest_bytes = (unsigned)EVP_MD_get_size(hashes[i])};
        for (unsigned j = 0; j < key_count; j++) prepare(&batch.items[j], groups[i], hashes[i], sizes[i], j);
        compare("reuse", names[i], batch.digest_bytes, sign_batch, &batch, stride, 0);
        batch.count = key_count;
        compare("rotating", names[i], batch.digest_bytes, sign_batch, &batch, key_count * stride, key_count);
        for (unsigned j = 0; j < key_count; j++) EVP_PKEY_CTX_free(batch.items[j].ctx);
    }
    return 0;
}
