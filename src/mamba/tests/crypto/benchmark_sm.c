// Public synthetic records and disposable SM2 keys. OpenSSL is linked only
// into this comparison driver. All Jvav calls use the raw span primitives.
#include "benchmark/timing.h"
#include <openssl/asn1t.h>
#include <openssl/core_names.h>
#include <openssl/ec.h>
#include <openssl/hmac.h>

extern void run_sm3(byte *, const byte *, size_t, const byte *, size_t, int);
extern int run_sm4(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int);
extern int run_sm2(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int);
extern int run_sm2_verify(const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t);

enum { MESSAGE = 32, RECORD = 16384, TAG = 16 };
static byte data[RECORD];
static const byte key[16] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15};
static const byte nonce[12] = {12, 0, 1};
static const byte aad[5] = {23, 3, 3, 64, 16};

static void digest(const void *input, bool jvav, byte *out, unsigned calls) {
    bool keyed = *(const bool *)input;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) run_sm3(out, key, sizeof(key), data, RECORD, keyed);
        else {
            unsigned length = 0;
            if (keyed) check(HMAC(EVP_sm3(), key, sizeof(key), data, RECORD, out, &length) != NULL);
            else check(EVP_Digest(data, RECORD, out, &length, EVP_sm3(), NULL) == 1);
            check(length == 32);
        }
    }
}

struct record {
    EVP_CIPHER *cipher;
    bool ccm;
    bool open;
    byte sealed[RECORD + TAG];
};

static void record(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct record *r = input;
    const byte *src = r->open ? r->sealed : data;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) {
            check(run_sm4(out, r->open ? RECORD : RECORD + TAG, key, sizeof(key), nonce, sizeof(nonce), aad, sizeof(aad), src, r->open ? RECORD + TAG : RECORD, 2 * r->ccm + r->open));
            continue;
        }
        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        check(ctx && EVP_CipherInit_ex(ctx, r->cipher, NULL, NULL, NULL, !r->open) == 1);
        check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_IVLEN, sizeof(nonce), NULL) == 1);
        if (r->open || r->ccm) check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, TAG, r->open ? (void *)(src + RECORD) : NULL) == 1);
        check(EVP_CipherInit_ex(ctx, NULL, NULL, key, nonce, !r->open) == 1);
        int length = 0;
        if (r->ccm) check(EVP_CipherUpdate(ctx, NULL, &length, NULL, RECORD) == 1);
        check(EVP_CipherUpdate(ctx, NULL, &length, aad, sizeof(aad)) == 1);
        check(EVP_CipherUpdate(ctx, out, &length, src, RECORD) == 1 && length == RECORD);
        if (!r->open || !r->ccm) check(EVP_CipherFinal_ex(ctx, out + RECORD, &length) == 1 && length == 0);
        if (!r->open) check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, TAG, out + RECORD) == 1);
        EVP_CIPHER_CTX_free(ctx);
    }
}

// EVP uses ASN.1 and the Jvav primitives use fixed-width coordinates.
// Convert only for cross-checks and fixture setup, outside the timer.
typedef struct {
    ASN1_INTEGER *x;
    ASN1_INTEGER *y;
    ASN1_OCTET_STRING *tag;
    ASN1_OCTET_STRING *encrypted;
} Ciphertext;

ASN1_SEQUENCE(Ciphertext) = {
    ASN1_SIMPLE(Ciphertext, x, ASN1_INTEGER),
    ASN1_SIMPLE(Ciphertext, y, ASN1_INTEGER),
    ASN1_SIMPLE(Ciphertext, tag, ASN1_OCTET_STRING),
    ASN1_SIMPLE(Ciphertext, encrypted, ASN1_OCTET_STRING)
} ASN1_SEQUENCE_END(Ciphertext)

IMPLEMENT_ASN1_FUNCTIONS(Ciphertext)

enum { RAW_CIPHER = 97 + MESSAGE, DER_MAX = 160 };

struct sm2_input {
    EVP_PKEY *key;
    byte sk[32];
    byte pk[65];
    byte raw_signature[64];
    byte der_signature[DER_MAX];
    size_t signature_size;
    byte raw_cipher[RAW_CIPHER];
    byte der_cipher[DER_MAX];
    size_t cipher_size;
};

static void read_signature(byte *raw, const byte *der, size_t length) {
    const byte *p = der;
    ECDSA_SIG *sig = d2i_ECDSA_SIG(NULL, &p, length);
    check(sig && p == der + length);
    check(BN_bn2binpad(ECDSA_SIG_get0_r(sig), raw, 32) == 32);
    check(BN_bn2binpad(ECDSA_SIG_get0_s(sig), raw + 32, 32) == 32);
    ECDSA_SIG_free(sig);
}

static int write_signature(byte *der, const byte *raw) {
    ECDSA_SIG *sig = ECDSA_SIG_new();
    check(sig && ECDSA_SIG_set0(sig, BN_bin2bn(raw, 32, NULL), BN_bin2bn(raw + 32, 32, NULL)) == 1);
    int length = i2d_ECDSA_SIG(sig, &der);
    check(length > 0 && length <= DER_MAX);
    ECDSA_SIG_free(sig);
    return length;
}

static void read_cipher(byte *raw, const byte *der, size_t length) {
    const byte *p = der;
    Ciphertext *ct = d2i_Ciphertext(NULL, &p, length);
    check(ct && p == der + length && ASN1_STRING_length(ct->tag) == 32 && ASN1_STRING_length(ct->encrypted) == MESSAGE);
    BIGNUM *bn = BN_new();
    check(bn && ASN1_INTEGER_to_BN(ct->x, bn) && BN_bn2binpad(bn, raw + 1, 32) == 32);
    check(ASN1_INTEGER_to_BN(ct->y, bn) && BN_bn2binpad(bn, raw + 33, 32) == 32);
    BN_free(bn);
    raw[0] = 4;
    memcpy(raw + 65, ASN1_STRING_get0_data(ct->tag), 32);
    memcpy(raw + 97, ASN1_STRING_get0_data(ct->encrypted), MESSAGE);
    Ciphertext_free(ct);
}

static int write_cipher(byte *der, const byte *raw) {
    Ciphertext *ct = Ciphertext_new();
    BIGNUM *bn = BN_new();
    check(raw[0] == 4 && ct && bn);
    check(BN_bin2bn(raw + 1, 32, bn) && BN_to_ASN1_INTEGER(bn, ct->x));
    check(BN_bin2bn(raw + 33, 32, bn) && BN_to_ASN1_INTEGER(bn, ct->y));
    BN_free(bn);
    check(ASN1_OCTET_STRING_set(ct->tag, raw + 65, 32) == 1);
    check(ASN1_OCTET_STRING_set(ct->encrypted, raw + 97, MESSAGE) == 1);
    int length = i2d_Ciphertext(ct, &der);
    check(length > 0 && length <= DER_MAX);
    Ciphertext_free(ct);
    return length;
}

static const byte identity[] = "1234567812345678";

static void sign_sm2(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct sm2_input *s = input;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) {
            check(run_sm2(out, 64, s->sk, 32, data, MESSAGE, identity, sizeof(identity) - 1, 1));
        } else {
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            EVP_PKEY_CTX *pctx = NULL;
            size_t length = DER_MAX;
            check(ctx && EVP_DigestSignInit(ctx, &pctx, EVP_sm3(), NULL, s->key) == 1);
            check(EVP_PKEY_CTX_set1_id(pctx, identity, sizeof(identity) - 1) == 1);
            check(EVP_DigestSign(ctx, out + 1, &length, data, MESSAGE) == 1 && length <= DER_MAX);
            out[0] = (byte)length;
            EVP_MD_CTX_free(ctx);
        }
    }
}

static void verify_sm2(const void *input, bool jvav, byte *out, unsigned calls) {
    (void)out;
    const struct sm2_input *s = input;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) {
            check(run_sm2_verify(s->raw_signature, 64, s->pk, 65, data, MESSAGE, identity, sizeof(identity) - 1));
        } else {
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            EVP_PKEY_CTX *pctx = NULL;
            check(ctx && EVP_DigestVerifyInit(ctx, &pctx, EVP_sm3(), NULL, s->key) == 1);
            check(EVP_PKEY_CTX_set1_id(pctx, identity, sizeof(identity) - 1) == 1);
            check(EVP_DigestVerify(ctx, s->der_signature, s->signature_size, data, MESSAGE) == 1);
            EVP_MD_CTX_free(ctx);
        }
    }
}

static void encrypt_sm2(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct sm2_input *s = input;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) {
            check(run_sm2(out, RAW_CIPHER, s->pk, 65, data, MESSAGE, identity, sizeof(identity) - 1, 2));
        } else {
            EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(s->key, NULL);
            size_t length = DER_MAX;
            check(ctx && EVP_PKEY_encrypt_init(ctx) == 1);
            check(EVP_PKEY_encrypt(ctx, out + 1, &length, data, MESSAGE) == 1 && length <= DER_MAX);
            out[0] = (byte)length;
            EVP_PKEY_CTX_free(ctx);
        }
    }
}

static void decrypt_sm2(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct sm2_input *s = input;
    for (unsigned i = 0; i < calls; ++i) {
        if (jvav) {
            check(run_sm2(out, MESSAGE, s->sk, 32, s->raw_cipher, RAW_CIPHER, identity, sizeof(identity) - 1, 3));
        } else {
            EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(s->key, NULL);
            size_t length = MESSAGE;
            check(ctx && EVP_PKEY_decrypt_init(ctx) == 1);
            check(EVP_PKEY_decrypt(ctx, out, &length, s->der_cipher, s->cipher_size) == 1 && length == MESSAGE);
            EVP_PKEY_CTX_free(ctx);
        }
    }
}

static void check_signature(const void *input, bool jvav, const byte *out) {
    struct sm2_input copy = *(const struct sm2_input *)input;
    if (jvav) copy.signature_size = write_signature(copy.der_signature, out);
    else read_signature(copy.raw_signature, out + 1, out[0]);
    verify_sm2(&copy, !jvav, NULL, 1);
}

static void check_ciphertext(const void *input, bool jvav, const byte *out) {
    struct sm2_input copy = *(const struct sm2_input *)input;
    if (jvav) copy.cipher_size = write_cipher(copy.der_cipher, out);
    else read_cipher(copy.raw_cipher, out + 1, out[0]);
    byte recovered[MESSAGE];
    decrypt_sm2(&copy, !jvav, recovered, 1);
    check(memcmp(data, recovered, MESSAGE) == 0);
}

static void compare_sm2(void) {
    struct sm2_input s = {0};
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, "SM2", NULL);
    check(ctx && EVP_PKEY_keygen_init(ctx) == 1 && EVP_PKEY_keygen(ctx, &s.key) == 1);
    EVP_PKEY_CTX_free(ctx);
    size_t length = 0;
    check(EVP_PKEY_get_octet_string_param(s.key, OSSL_PKEY_PARAM_PUB_KEY, s.pk, sizeof(s.pk), &length) == 1 && length == sizeof(s.pk));
    BIGNUM *bn = NULL;
    check(EVP_PKEY_get_bn_param(s.key, OSSL_PKEY_PARAM_PRIV_KEY, &bn) == 1 && BN_bn2binpad(bn, s.sk, 32) == 32);
    BN_clear_free(bn);
    byte tmp[DER_MAX + 1];
    sign_sm2(&s, false, tmp, 1);
    s.signature_size = tmp[0];
    memcpy(s.der_signature, tmp + 1, s.signature_size);
    read_signature(s.raw_signature, tmp + 1, s.signature_size);
    encrypt_sm2(&s, false, tmp, 1);
    s.cipher_size = tmp[0];
    memcpy(s.der_cipher, tmp + 1, s.cipher_size);
    read_cipher(s.raw_cipher, tmp + 1, s.cipher_size);
    compare_checked("reuse", "SM2-sign", MESSAGE, sign_sm2, &s, sizeof(tmp), 0, check_signature);
    compare("reuse", "SM2-verify", MESSAGE, verify_sm2, &s, 0, 0);
    compare_checked("reuse", "SM2-encrypt", MESSAGE, encrypt_sm2, &s, sizeof(tmp), 0, check_ciphertext);
    compare("reuse", "SM2-decrypt", MESSAGE, decrypt_sm2, &s, MESSAGE, 0);
    EVP_PKEY_free(s.key);
    OPENSSL_cleanse(s.sk, sizeof(s.sk));
}

int main(void) {
    benchmark_header();
    for (size_t i = 0; i < sizeof(data); ++i) data[i] = (byte)i;
    compare_sm2();
    bool keyed = false;
    compare("single", "SM3", RECORD, digest, &keyed, 32, 0);
    keyed = true;
    compare("single", "HMAC-SM3", RECORD, digest, &keyed, 32, 0);
    for (int i = 0; i < 2; ++i) {
        const char *name = i ? "SM4-CCM" : "SM4-GCM";
        struct record r = {.cipher = EVP_CIPHER_fetch(NULL, name, NULL), .ccm = i};
        if (!r.cipher) {
            fprintf(stderr, "Skipping %s, unavailable from this OpenSSL provider\n", name);
            ERR_clear_error();
            continue;
        }
        record(&r, false, r.sealed, 1);
        compare("records", i ? "SM4-CCM-seal" : "SM4-GCM-seal", RECORD, record, &r, RECORD + TAG, 0);
        r.open = true;
        compare("records", i ? "SM4-CCM-open" : "SM4-GCM-open", RECORD, record, &r, RECORD, 0);
        EVP_CIPHER_free(r.cipher);
    }
    return 0;
}
