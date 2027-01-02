// Streaming digests, HMAC, HKDF and the AES-128-CCM TLS profiles.
// All keys, nonces and repeated inputs in this benchmark are public fixtures.
#include "timing.h"
#include <openssl/core_names.h>
#include <openssl/kdf.h>
#include <openssl/params.h>

extern int run_hash_chunks(byte *, size_t, const byte *, size_t, const byte *, int);
extern int run_hkdf(byte *, size_t, const byte *, const byte *, const byte *, int);
extern int run_aead(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int);

enum { record_size = 16384, chunk = 1024 };
static byte message[record_size], key[32], salt[16], info[24], nonce[12], aad[13];

struct digest {
    const char *name;
    size_t size;
    int op;
    const EVP_MD *md;
    EVP_MAC *mac;
};

static void incremental(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct digest *d = input;
    for (unsigned call = 0; call < calls; ++call) {
        if (jvav) {
            check(run_hash_chunks(out, d->size, message, record_size, key, d->op) == 1);
        } else if (d->mac) {
            EVP_MAC_CTX *ctx = EVP_MAC_CTX_new(d->mac);
            OSSL_PARAM parameters[] = {
                OSSL_PARAM_utf8_string(OSSL_MAC_PARAM_DIGEST, (char *)d->name, 0), OSSL_PARAM_END
            };
            size_t n = 0;
            check(ctx && EVP_MAC_init(ctx, key, sizeof key, parameters) == 1);
            for (unsigned i = 0; i < record_size; i += chunk)
                check(EVP_MAC_update(ctx, message + i, chunk) == 1);
            check(EVP_MAC_final(ctx, out, &n, d->size) == 1 && n == d->size);
            EVP_MAC_CTX_free(ctx);
        } else {
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            check(ctx && EVP_DigestInit_ex(ctx, d->md, NULL) == 1);
            for (unsigned i = 0; i < record_size; i += chunk)
                check(EVP_DigestUpdate(ctx, message + i, chunk) == 1);
            if (d->op == 6 || d->op == 7) {
                check(EVP_DigestSqueeze(ctx, out, 137) == 1);
                check(EVP_DigestSqueeze(ctx, out + 137, d->size - 137) == 1);
            } else {
                unsigned n = 0;
                check(EVP_DigestFinal_ex(ctx, out, &n) == 1 && n == d->size);
            }
            EVP_MD_CTX_free(ctx);
        }
    }
}

struct derivation {
    EVP_KDF *kdf;
    const char *digest;
    int op;
    size_t bytes;
};

static void derive(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct derivation *d = input;
    OSSL_PARAM parameters[] = {
        OSSL_PARAM_utf8_string(OSSL_KDF_PARAM_DIGEST, (char *)d->digest, 0),
        OSSL_PARAM_octet_string(OSSL_KDF_PARAM_KEY, key, sizeof key),
        OSSL_PARAM_octet_string(OSSL_KDF_PARAM_SALT, salt, sizeof salt),
        OSSL_PARAM_octet_string(OSSL_KDF_PARAM_INFO, info, sizeof info),
        OSSL_PARAM_END
    };
    for (unsigned call = 0; call < calls; ++call) {
        if (jvav) {
            check(run_hkdf(out, d->bytes, key, salt, info, d->op) == 1);
        } else {
            EVP_KDF_CTX *ctx = EVP_KDF_CTX_new(d->kdf);
            check(ctx && EVP_KDF_derive(ctx, out, d->bytes, parameters) == 1);
            EVP_KDF_CTX_free(ctx);
        }
    }
}

struct ccm {
    EVP_CIPHER *cipher;
    bool opening;
    int length;
    int tag;
    byte sealed[record_size + 16];
};

static void record(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct ccm *r = input;
    const byte *src = r->opening ? r->sealed : message;
    int length = r->length;
    for (unsigned call = 0; call < calls; ++call) {
        if (jvav) {
            int op = (r->tag == 16 ? 7 : 9) + r->opening;
            check(run_aead(out, r->opening ? length : length + r->tag, key, 16, nonce, sizeof nonce, aad, sizeof aad, src, r->opening ? length + r->tag : length, op) == 1);
        } else {
            EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
            int n = 0;
            check(ctx && EVP_CipherInit_ex(ctx, r->cipher, NULL, NULL, NULL, !r->opening) == 1);
            check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, sizeof nonce, NULL) == 1);
            check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, r->tag, r->opening ? (void *)(src + length) : NULL) == 1);
            check(EVP_CipherInit_ex(ctx, NULL, NULL, key, nonce, !r->opening) == 1);
            check(EVP_CipherUpdate(ctx, NULL, &n, NULL, length) == 1);
            check(EVP_CipherUpdate(ctx, NULL, &n, aad, sizeof aad) == 1);
            check(EVP_CipherUpdate(ctx, out, &n, src, length) == 1 && n == length);
            if (!r->opening) {
                check(EVP_CipherFinal_ex(ctx, out + n, &n) == 1 && n == 0);
                check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, r->tag, out + length) == 1);
            }
            EVP_CIPHER_CTX_free(ctx);
        }
    }
}

int main(void) {
    benchmark_header();
    for (size_t i = 0; i < sizeof message; ++i) message[i] = (byte)(i * 157 + i / 256);
    for (size_t i = 0; i < sizeof key; ++i) key[i] = (byte)(i + 1);
    for (size_t i = 0; i < sizeof info; ++i) info[i] = (byte)(i + 2);
    for (size_t i = 0; i < sizeof salt; ++i) salt[i] = (byte)(i + 3);
    for (size_t i = 0; i < sizeof nonce; ++i) nonce[i] = (byte)(i + 4);
    for (size_t i = 0; i < sizeof aad; ++i) aad[i] = (byte)(i + 5);
    EVP_MAC *hmac = EVP_MAC_fetch(NULL, "HMAC", NULL);
    EVP_KDF *hkdf = EVP_KDF_fetch(NULL, "HKDF", NULL);
    check(hmac && hkdf);
    const struct digest cases[] = {
        {"SHA256", 32, 0, EVP_sha256(), NULL}, {"SHA512", 64, 1, EVP_sha512(), NULL},
        {"SHA3-224", 28, 2, EVP_sha3_224(), NULL}, {"SHA3-256", 32, 3, EVP_sha3_256(), NULL},
        {"SHA3-384", 48, 4, EVP_sha3_384(), NULL}, {"SHA3-512", 64, 5, EVP_sha3_512(), NULL},
        {"SHAKE128", 512, 6, EVP_shake128(), NULL}, {"SHAKE256", 512, 7, EVP_shake256(), NULL},
        {"SHA256", 32, 8, NULL, hmac}, {"SHA384", 48, 9, NULL, hmac}, {"SHA512", 64, 10, NULL, hmac},
    };
    char name[64];
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const struct digest *d = &cases[i];
        snprintf(name, sizeof name, "%s%s", d->mac ? "HMAC-" : "", d->name);
        compare("incremental", name, record_size, incremental, d, d->size, 0);
        if (!d->mac) continue;
        for (size_t bytes = 32; bytes <= 128; bytes *= 4) {
            const struct derivation k = {hkdf, d->name, d->op - 8, bytes};
            snprintf(name, sizeof name, "HKDF-%s", d->name);
            compare("single", name, bytes, derive, &k, bytes, 0);
        }
    }
    EVP_MAC_free(hmac);
    EVP_KDF_free(hkdf);

    struct ccm r = {.cipher = EVP_CIPHER_fetch(NULL, "AES-128-CCM", NULL)};
    check(r.cipher);
    const int lengths[] = {32, 255, 1024, record_size};
    for (r.tag = 8; r.tag <= 16; r.tag += 8) {
        for (size_t i = 0; i < sizeof lengths / sizeof lengths[0]; ++i) {
            r.length = lengths[i];
            r.opening = false;
            record(&r, false, r.sealed, 1);
            snprintf(name, sizeof name, "AES-128-CCM-%d-seal", r.tag);
            compare("records", name, r.length, record, &r, r.length + r.tag, 0);
            r.opening = true;
            snprintf(name, sizeof name, "AES-128-CCM-%d-open", r.tag);
            compare("records", name, r.length, record, &r, r.length, 0);
        }
    }
    EVP_CIPHER_free(r.cipher);
    return 0;
}
