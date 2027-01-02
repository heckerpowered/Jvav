// Same-process CPU comparison of the native Jvav test entry points and OpenSSL EVP.
#include "timing.h"
#include <openssl/core_names.h>
#include <openssl/rand.h>

// See x25519.jvav, ed25519.jvav, nist.jvav, sha.jvav and aead.jvav.
extern int run_x25519(byte *, const byte *, const byte *, int);
extern int run_ed(byte *, const byte *, const byte *, size_t, int);
extern int run_ecdsa(const byte *, size_t, const byte *, size_t, const byte *, size_t, int);
extern void run_sha(byte *, size_t, const byte *, size_t, int);
extern int run_aead(byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, const byte *, size_t, int);

enum { record_size = 16384, tag_size = 16, rotating_keys = 64 };
static byte message[1048576], key[32];

static void public_key(int type, const byte *seed, byte *out) {
    EVP_PKEY *sk = EVP_PKEY_new_raw_private_key(type, NULL, seed, 32);
    size_t size = 32;
    check(sk && EVP_PKEY_get_raw_public_key(sk, out, &size) == 1 && size == 32);
    EVP_PKEY_free(sk);
}

struct exchange {
    byte peer[32];
    EVP_PKEY *sk, *pk;
    EVP_PKEY_CTX *derive;
};

static EVP_PKEY_CTX *derive_context(EVP_PKEY *sk, EVP_PKEY *pk) {
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(sk, NULL);
    check(ctx && EVP_PKEY_derive_init(ctx) == 1 && EVP_PKEY_derive_set_peer(ctx, pk) == 1);
    return ctx;
}

static void x25519(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct exchange *x = input;
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) {
            check(run_x25519(out, key, x ? x->peer : NULL, x ? 2 : 1) == 1);
        } else if (!x) {
            public_key(EVP_PKEY_X25519, key, out);
        } else {
            EVP_PKEY *sk = x->sk ? x->sk : EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, key, 32);
            EVP_PKEY *pk = x->pk ? x->pk : EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, x->peer, 32);
            check(sk && pk);
            EVP_PKEY_CTX *ctx = x->derive ? x->derive : derive_context(sk, pk);
            size_t size = 32;
            check(EVP_PKEY_derive(ctx, out, &size) == 1 && size == 32);
            if (!x->derive) EVP_PKEY_CTX_free(ctx);
            if (!x->pk) EVP_PKEY_free(pk);
            if (!x->sk) EVP_PKEY_free(sk);
        }
    }
}

static void compare_x25519(void) {
    struct exchange x = {0};
    byte seed[32];
    memcpy(seed, key, sizeof(seed));
    seed[0] = 123;
    public_key(EVP_PKEY_X25519, seed, x.peer);
    compare("single", "X25519-public", 0, x25519, NULL, 32, 0);
    compare("single", "X25519-shared", 0, x25519, &x, 32, 0);
    x.sk = EVP_PKEY_new_raw_private_key(EVP_PKEY_X25519, NULL, key, 32);
    x.pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_X25519, NULL, x.peer, 32);
    check(x.sk && x.pk);
    compare("reuse", "X25519-reuse-keys", 0, x25519, &x, 32, 0);
    x.derive = derive_context(x.sk, x.pk);
    compare("reuse", "X25519-reuse-ctx", 0, x25519, &x, 32, 0);
    EVP_PKEY_CTX_free(x.derive);
    EVP_PKEY_free(x.pk);
    EVP_PKEY_free(x.sk);
}

struct ed_input {
    byte pk[32], signature[64];
    bool verify;
    EVP_PKEY *pkey;
    EVP_MD_CTX *ctx;
};

static EVP_PKEY *ed_key(const struct ed_input *ed) {
    if (ed->verify) return EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, ed->pk, 32);
    return EVP_PKEY_new_raw_private_key(EVP_PKEY_ED25519, NULL, key, 32);
}

static void ed25519(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct ed_input *ed = input;
    for (unsigned i = 0; i < calls; i++) {
        if (!ed) {
            if (jvav) check(run_ed(out, key, NULL, 0, 0) == 1);
            else public_key(EVP_PKEY_ED25519, key, out);
        } else if (jvav) {
            if (ed->verify) check(run_ed((byte *)ed->signature, ed->pk, message, 32, 2) == 1);
            else check(run_ed(out, key, message, 32, 1) == 1);
        } else {
            EVP_PKEY *pkey = ed->pkey ? ed->pkey : ed_key(ed);
            EVP_MD_CTX *ctx = ed->ctx ? ed->ctx : EVP_MD_CTX_new();
            check(pkey && ctx);
            if (ed->verify) {
                check(EVP_DigestVerifyInit(ctx, NULL, NULL, NULL, pkey) == 1);
                check(EVP_DigestVerify(ctx, ed->signature, 64, message, 32) == 1);
            } else {
                size_t size = 64;
                check(EVP_DigestSignInit(ctx, NULL, NULL, NULL, pkey) == 1);
                check(EVP_DigestSign(ctx, out, &size, message, 32) == 1 && size == 64);
            }
            if (!ed->ctx) EVP_MD_CTX_free(ctx);
            if (!ed->pkey) EVP_PKEY_free(pkey);
        }
    }
}

static void compare_ed25519(void) {
    struct ed_input ed = {0};
    public_key(EVP_PKEY_ED25519, key, ed.pk);
    ed25519(&ed, false, ed.signature, 1);
    compare("single", "Ed25519-public", 0, ed25519, NULL, 32, 0);
    for (int verify = 0; verify <= 1; verify++) {
        ed.verify = verify;
        const char *name = verify ? "Ed25519-verify" : "Ed25519-sign";
        compare("single", name, 32, ed25519, &ed, verify ? 0 : 64, 0);
        ed.pkey = ed_key(&ed);
        ed.ctx = EVP_MD_CTX_new();
        check(ed.pkey && ed.ctx);
        compare("reuse", name, 32, ed25519, &ed, verify ? 0 : 64, 0);
        EVP_MD_CTX_free(ed.ctx);
        EVP_PKEY_free(ed.pkey);
        ed.ctx = NULL;
        ed.pkey = NULL;
    }
}

static char groups[][16] = {"prime256v1", "secp384r1", "secp521r1"};
static const byte sample[] = "sample";

struct ec_vector {
    byte signature[145], pk[133], digest[64];
    size_t signature_size, pk_size;
    unsigned digest_size;
    EVP_PKEY_CTX *verify;
};

struct ec_input {
    int curve;
    const EVP_MD *hash;
    unsigned count;
    struct ec_vector vectors[rotating_keys];
};

static EVP_PKEY *ec_public_key(int curve, const struct ec_vector *v) {
    EVP_PKEY_CTX *from = EVP_PKEY_CTX_new_from_name(NULL, "EC", NULL);
    OSSL_PARAM params[] = {
        OSSL_PARAM_construct_utf8_string(OSSL_PKEY_PARAM_GROUP_NAME, groups[curve], 0),
        OSSL_PARAM_construct_octet_string(OSSL_PKEY_PARAM_PUB_KEY, (void *)v->pk, v->pk_size),
        OSSL_PARAM_construct_end()
    };
    EVP_PKEY *pk = NULL;
    check(from && EVP_PKEY_fromdata_init(from) == 1);
    check(EVP_PKEY_fromdata(from, &pk, EVP_PKEY_PUBLIC_KEY, params) == 1);
    EVP_PKEY_CTX_free(from);
    return pk;
}

static void prepare_verify(struct ec_vector *v, int curve, const EVP_MD *hash) {
    EVP_PKEY *pk = ec_public_key(curve, v);
    v->verify = EVP_PKEY_CTX_new(pk, NULL);
    check(v->verify && EVP_PKEY_verify_init(v->verify) == 1);
    check(EVP_PKEY_CTX_set_signature_md(v->verify, hash) == 1);
    EVP_PKEY_free(pk);
}

static void fresh_vector(struct ec_vector *v, int curve, const EVP_MD *hash) {
    EVP_PKEY *sk = EVP_PKEY_Q_keygen(NULL, NULL, "EC", groups[curve]);
    check(sk && EVP_PKEY_get_octet_string_param(sk, OSSL_PKEY_PARAM_PUB_KEY, v->pk, sizeof(v->pk), &v->pk_size) == 1);
    v->digest_size = EVP_MD_get_size(hash);
    check(v->digest_size <= sizeof(v->digest) && RAND_bytes(v->digest, v->digest_size) == 1);
    EVP_PKEY_CTX *sign = EVP_PKEY_CTX_new(sk, NULL);
    check(sign && EVP_PKEY_sign_init(sign) == 1 && EVP_PKEY_CTX_set_signature_md(sign, hash) == 1);
    v->signature_size = sizeof(v->signature);
    check(EVP_PKEY_sign(sign, v->signature, &v->signature_size, v->digest, v->digest_size) == 1);
    EVP_PKEY_CTX_free(sign);
    EVP_PKEY_free(sk);
    prepare_verify(v, curve, hash);
}

static void ecdsa(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct ec_input *ec = input;
    (void)out;
    for (unsigned i = 0; i < calls; i++) {
        const struct ec_vector *v = &ec->vectors[i % ec->count];
        if (jvav) {
            const byte *data = v->verify ? v->digest : sample;
            unsigned size = v->verify ? v->digest_size : sizeof(sample) - 1;
            check(run_ecdsa(v->signature, v->signature_size, v->pk, v->pk_size, data, size, v->verify ? 3 : ec->curve) == 1);
        } else if (v->verify) {
            check(EVP_PKEY_verify(v->verify, v->signature, v->signature_size, v->digest, v->digest_size) == 1);
        } else {
            EVP_PKEY *pk = ec_public_key(ec->curve, v);
            EVP_MD_CTX *ctx = EVP_MD_CTX_new();
            check(ctx && EVP_DigestVerifyInit(ctx, NULL, ec->hash, NULL, pk) == 1);
            check(EVP_DigestVerify(ctx, v->signature, v->signature_size, sample, sizeof(sample) - 1) == 1);
            EVP_MD_CTX_free(ctx);
            EVP_PKEY_free(pk);
        }
    }
}

static void compare_ecdsa(void) {
    const EVP_MD *hashes[] = {EVP_sha256(), EVP_sha384(), EVP_sha512()};
    const char *names[] = {"P256-verify", "P384-verify", "P521-verify"};
    const unsigned passes[] = {8, 2, 1};
    for (int curve = 0; curve < 3; curve++) {
        struct ec_input ec = {.curve = curve, .hash = hashes[curve], .count = 1};
        struct ec_vector *v = &ec.vectors[0];
        v->signature_size = getchar();
        v->pk_size = getchar();
        check(v->signature_size > 0 && v->signature_size <= sizeof(v->signature));
        check(v->pk_size > 0 && v->pk_size <= sizeof(v->pk));
        check(fread(v->signature, 1, v->signature_size, stdin) == v->signature_size);
        check(fread(v->pk, 1, v->pk_size, stdin) == v->pk_size);
        compare("single", names[curve], sizeof(sample) - 1, ecdsa, &ec, 0, 0);
        check(EVP_Digest(sample, sizeof(sample) - 1, v->digest, &v->digest_size, ec.hash, NULL) == 1);
        prepare_verify(v, curve, ec.hash);
        compare("reuse", names[curve], v->digest_size, ecdsa, &ec, 0, 0);
        EVP_PKEY_CTX_free(v->verify);

        ec.count = rotating_keys;
        for (unsigned i = 0; i < ec.count; i++) fresh_vector(&ec.vectors[i], curve, ec.hash);
        compare("rotating", names[curve], v->digest_size, ecdsa, &ec, 0, passes[curve] * ec.count);
        for (unsigned i = 0; i < ec.count; i++) EVP_PKEY_CTX_free(ec.vectors[i].verify);
    }
    check(getchar() == EOF && !ferror(stdin));
}

struct hash_input {
    const EVP_MD *hash;
    EVP_MD_CTX *ctx;
    unsigned bytes, output_size;
    int op;
};

static void digest(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct hash_input *h = input;
    unsigned length;
    if (jvav) {
        for (unsigned i = 0; i < calls; i++) run_sha(out, h->output_size, message, h->bytes, h->op);
    } else if (h->ctx) {
        for (unsigned i = 0; i < calls; i++) {
            check(EVP_DigestInit_ex(h->ctx, h->hash, NULL) == 1);
            check(EVP_DigestUpdate(h->ctx, message, h->bytes) == 1);
            check(EVP_DigestFinal_ex(h->ctx, out, &length) == 1 && length == h->output_size);
        }
    } else {
        for (unsigned i = 0; i < calls; i++) {
            check(EVP_Digest(message, h->bytes, out, &length, h->hash, NULL) == 1 && length == h->output_size);
        }
    }
}

static void compare_digests(void) {
    const char *names[] = {"SHA256", "SHA512", "SHA3-256"};
    const int ops[] = {1, 3, 7};
    const EVP_MD *algorithms[] = {EVP_sha256(), EVP_sha512(), EVP_sha3_256()};
    const unsigned sizes[] = {0, 32, 64, 256, 1024, 4096, record_size, sizeof(message)};
    for (int i = 0; i < 3; i++) {
        struct hash_input h = {.hash = algorithms[i], .op = ops[i], .bytes = record_size};
        h.output_size = EVP_MD_get_size(h.hash);
        check(h.output_size == (i == 1 ? 64 : 32));
        compare("single", names[i], h.bytes, digest, &h, h.output_size, 0);
        EVP_MD *hash = EVP_MD_fetch(NULL, names[i], NULL);
        h.hash = hash;
        h.ctx = EVP_MD_CTX_new();
        check(h.hash && h.ctx);
        compare("reuse", names[i], h.bytes, digest, &h, h.output_size, 0);
        for (size_t j = 0; j < countof(sizes); j++) {
            h.bytes = sizes[j];
            compare("digests", names[i], h.bytes, digest, &h, h.output_size, 0);
        }
        EVP_MD_CTX_free(h.ctx);
        EVP_MD_free(hash);
    }
}

struct record {
    const EVP_CIPHER *cipher;
    EVP_CIPHER_CTX *ctx;
    int key_size, bytes, seal_op;
    byte nonce[12];
    byte sealed[record_size + tag_size];
    bool open;
};

static void aead(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct record *r = input;
    static const byte aad[] = {23, 3, 3, 64, 16};
    const EVP_CIPHER *cipher = r->ctx ? NULL : r->cipher;
    const byte *raw_key = r->ctx ? NULL : key;
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) {
            const byte *data = r->open ? r->sealed : message;
            int input_size = r->bytes + (r->open ? tag_size : 0);
            int output_size = r->bytes + (r->open ? 0 : tag_size);
            check(run_aead(out, output_size, key, r->key_size, r->nonce, sizeof(r->nonce), aad, sizeof(aad), data, input_size, r->seal_op + r->open) == 1);
            continue;
        }
        EVP_CIPHER_CTX *ctx = r->ctx ? r->ctx : EVP_CIPHER_CTX_new();
        check(ctx);
        int written, tail;
        if (r->open) {
            check(EVP_DecryptInit_ex(ctx, cipher, NULL, raw_key, r->nonce) == 1);
            check(EVP_DecryptUpdate(ctx, NULL, &written, aad, sizeof(aad)) == 1);
            check(EVP_DecryptUpdate(ctx, out, &written, r->sealed, r->bytes) == 1);
            check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, tag_size, (void *)(r->sealed + r->bytes)) == 1);
            check(EVP_DecryptFinal_ex(ctx, out + written, &tail) == 1 && written + tail == r->bytes);
        } else {
            check(EVP_EncryptInit_ex(ctx, cipher, NULL, raw_key, r->nonce) == 1);
            check(EVP_EncryptUpdate(ctx, NULL, &written, aad, sizeof(aad)) == 1);
            check(EVP_EncryptUpdate(ctx, out, &written, message, r->bytes) == 1);
            check(EVP_EncryptFinal_ex(ctx, out + written, &tail) == 1 && written + tail == r->bytes);
            check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, tag_size, out + r->bytes) == 1);
        }
        if (!r->ctx) EVP_CIPHER_CTX_free(ctx);
    }
}

static void compare_records(void) {
    const char *names[] = {"AES128-GCM", "AES256-GCM", "ChaCha20-Poly1305"};
    const EVP_CIPHER *ciphers[] = {EVP_aes_128_gcm(), EVP_aes_256_gcm(), EVP_chacha20_poly1305()};
    const int sizes[] = {16, 128, 512, 1024, 1450, 4096, record_size};
    for (int i = 0; i < 3; i++) {
        struct record r = {.cipher = ciphers[i], .key_size = i == 0 ? 16 : 32, .bytes = record_size, .seal_op = i == 2 ? 2 : 0};
        char open_name[32], seal_name[32];
        snprintf(open_name, sizeof(open_name), "%s-open", names[i]);
        snprintf(seal_name, sizeof(seal_name), "%s-seal", names[i]);
        aead(&r, false, r.sealed, 1);
        compare("single", names[i], r.bytes, aead, &r, r.bytes + tag_size, 0);
        for (int open = 0; open <= 1; open++) {
            r.open = open;
            r.ctx = EVP_CIPHER_CTX_new();
            check(r.ctx && EVP_CipherInit_ex(r.ctx, r.cipher, NULL, key, r.nonce, !open) == 1);
            compare("reuse", open ? open_name : names[i], r.bytes, aead, &r, r.bytes + (open ? 0 : tag_size), 0);
            EVP_CIPHER_CTX_free(r.ctx);
            r.ctx = NULL;
        }
        for (size_t j = 0; j < countof(sizes); j++) {
            // Repeat only the same public benchmark record with a given key and nonce.
            r.nonce[0] = i;
            r.nonce[1] = j + 1;
            r.bytes = sizes[j];
            r.open = false;
            aead(&r, false, r.sealed, 1);
            compare("records", seal_name, r.bytes, aead, &r, r.bytes + tag_size, 0);
            r.open = true;
            compare("records", open_name, r.bytes, aead, &r, r.bytes, 0);
        }
    }
}

int main(void) {
    for (size_t i = 0; i < sizeof(message); i++) message[i] = (byte)i;
    for (size_t i = 0; i < sizeof(key); i++) key[i] = (byte)i;
    benchmark_header();
    compare_x25519();
    compare_ed25519();
    compare_ecdsa();
    compare_digests();
    compare_records();
    return EXIT_SUCCESS;
}
