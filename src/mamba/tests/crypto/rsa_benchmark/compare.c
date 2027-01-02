// RSA and SHA-256, preloaded key, fresh operation context. Generation
// includes writing all seven fixed-width components in each implementation.
#include "../benchmark/timing.h"
#include <openssl/bn.h>
#include <openssl/core_names.h>
#include <openssl/param_build.h>
#include <openssl/rsa.h>

extern size_t rsa_prepared_size(void);
extern int rsa_prepare_key(void *ctx, const byte *storage, size_t modulus_size);
extern int run_rsa_prepared(int op, const void *prepared, const byte *input, const byte *digest, byte *out);
extern int run_rsa_benchmark(int op, byte *storage, size_t modulus_size, const byte *input, const byte *digest, byte *out);

enum operation { generate, sign_pss, verify_pss, encrypt_oaep, decrypt_oaep };
enum { max_size = 512, hash_size = 32 };
static const char *const fields[] = {
    OSSL_PKEY_PARAM_RSA_N, OSSL_PKEY_PARAM_RSA_D, OSSL_PKEY_PARAM_RSA_FACTOR1,
    OSSL_PKEY_PARAM_RSA_FACTOR2, OSSL_PKEY_PARAM_RSA_EXPONENT1, OSSL_PKEY_PARAM_RSA_EXPONENT2,
    OSSL_PKEY_PARAM_RSA_COEFFICIENT1
};

struct fixture {
    enum operation op;
    EVP_PKEY *key;
    byte *params;
    const byte *input;
    const byte *digest;
    size_t modulus_size;
    const void *prepared;
};

static void export_key(EVP_PKEY *key, byte *out) {
    const int modulus_size = EVP_PKEY_get_size(key);
    check(modulus_size > 0 && modulus_size <= max_size);
    BIGNUM *value = NULL;
    check(EVP_PKEY_get_bn_param(key, OSSL_PKEY_PARAM_RSA_E, &value) && BN_is_word(value, 65537));
    for (size_t i = 0; i < countof(fields); i++) {
        int width = i < 2 ? modulus_size : modulus_size / 2;
        check(EVP_PKEY_get_bn_param(key, fields[i], &value) == 1);
        check(BN_bn2binpad(value, out, width) == width);
        out += width;
    }
    BN_clear_free(value);
}

static void check_generated(const void *input, bool jvav, const byte *out) {
    const struct fixture *f = input;
    const int modulus_size = (int)f->modulus_size;
    (void)jvav;
    OSSL_PARAM_BLD *builder = OSSL_PARAM_BLD_new();
    BIGNUM *values[countof(fields)];
    check(builder && OSSL_PARAM_BLD_push_uint(builder, OSSL_PKEY_PARAM_RSA_E, 65537));
    for (size_t i = 0; i < countof(fields); i++) {
        int width = i < 2 ? modulus_size : modulus_size / 2;
        values[i] = BN_bin2bn(out, width, NULL);
        check(values[i] && OSSL_PARAM_BLD_push_BN(builder, fields[i], values[i]));
        out += width;
    }
    OSSL_PARAM *params = OSSL_PARAM_BLD_to_param(builder);
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new_from_name(NULL, "RSA", NULL);
    EVP_PKEY *key = NULL;
    check(params && ctx && EVP_PKEY_fromdata_init(ctx) == 1);
    check(EVP_PKEY_fromdata(ctx, &key, EVP_PKEY_KEYPAIR, params) == 1);
    EVP_PKEY_CTX *verify = EVP_PKEY_CTX_new(key, NULL);
    check(verify && EVP_PKEY_get_bits(key) == modulus_size * 8 && EVP_PKEY_pairwise_check(verify) == 1);
    EVP_PKEY_CTX_free(verify);
    EVP_PKEY_free(key);
    EVP_PKEY_CTX_free(ctx);
    OSSL_PARAM_free(params);
    OSSL_PARAM_BLD_free(builder);
    for (size_t i = 0; i < countof(values); i++) BN_clear_free(values[i]);
}

static void openssl_call(const struct fixture *f, byte *out) {
    const size_t modulus_size = f->modulus_size;
    if (f->op == generate) {
        EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "RSA", modulus_size * 8);
        check(key);
        export_key(key, out);
        EVP_PKEY_free(key);
        return;
    }
    EVP_PKEY_CTX *ctx = EVP_PKEY_CTX_new(f->key, NULL);
    size_t length = modulus_size;
    check(ctx);
    if (f->op == sign_pss || f->op == verify_pss) {
        check((f->op == sign_pss ? EVP_PKEY_sign_init(ctx) : EVP_PKEY_verify_init(ctx)) == 1);
        check(EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_PSS_PADDING) == 1);
        check(EVP_PKEY_CTX_set_signature_md(ctx, EVP_sha256()) == 1);
        check(EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, EVP_sha256()) == 1);
        check(EVP_PKEY_CTX_set_rsa_pss_saltlen(ctx, hash_size) == 1);
        if (f->op == sign_pss) {
            check(EVP_PKEY_sign(ctx, out, &length, f->digest, hash_size) == 1 && length == modulus_size);
        } else {
            check(EVP_PKEY_verify(ctx, f->input, modulus_size, f->digest, hash_size) == 1);
        }
    } else {
        check((f->op == encrypt_oaep ? EVP_PKEY_encrypt_init(ctx) : EVP_PKEY_decrypt_init(ctx)) == 1);
        check(EVP_PKEY_CTX_set_rsa_padding(ctx, RSA_PKCS1_OAEP_PADDING) == 1);
        check(EVP_PKEY_CTX_set_rsa_oaep_md(ctx, EVP_sha256()) == 1);
        check(EVP_PKEY_CTX_set_rsa_mgf1_md(ctx, EVP_sha256()) == 1);
        if (f->op == encrypt_oaep) {
            check(EVP_PKEY_encrypt(ctx, out, &length, f->digest, hash_size) == 1 && length == modulus_size);
        } else {
            check(EVP_PKEY_decrypt(ctx, out, &length, f->input, modulus_size) == 1 && length == hash_size);
        }
    }
    EVP_PKEY_CTX_free(ctx);
}

static void run(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct fixture *f = input;
    for (unsigned i = 0; i < calls; i++) {
        if (jvav && f->prepared && (f->op == verify_pss || f->op == encrypt_oaep)) {
            check(run_rsa_prepared(f->op, f->prepared, f->input, f->digest, out) == 1);
        } else if (jvav) {
            check(run_rsa_benchmark(f->op, f->op == generate ? out : f->params, f->modulus_size, f->input, f->digest, out) == 1);
        } else {
            openssl_call(f, out);
        }
    }
}

static void check_output(const void *input, bool jvav, const byte *out) {
    struct fixture f = *(const struct fixture *)input;
    if (f.op == decrypt_oaep) {
        check(memcmp(out, f.digest, hash_size) == 0);
        return;
    }
    f.input = out;
    f.op = f.op == sign_pss ? verify_pss : decrypt_oaep;
    byte result[max_size];
    run(&f, !jvav, result, 1);
    if (f.op == decrypt_oaep) check(memcmp(result, f.digest, hash_size) == 0);
}

static void measure_key(size_t modulus_size) {
    const size_t bits = modulus_size * 8;
    byte digest[hash_size], params[9 * max_size / 2], signature[max_size], ciphertext[max_size];
    for (unsigned i = 0; i < hash_size; i++) digest[i] = (byte)i;
    EVP_PKEY *key = EVP_PKEY_Q_keygen(NULL, NULL, "RSA", bits);
    check(key && EVP_PKEY_get_size(key) == (int)modulus_size);
    export_key(key, params);
    void *prepared = calloc(1, rsa_prepared_size());
    check(prepared && rsa_prepare_key(prepared, params, modulus_size));
    struct fixture f = {sign_pss, key, params, NULL, digest, modulus_size, prepared};
    char name[48];
    openssl_call(&f, signature);
    snprintf(name, sizeof name, "RSA-%zu-PSS-sign", bits);
    compare_checked("reuse", name, hash_size, run, &f, modulus_size, 0, check_output);
    f.op = verify_pss;
    f.input = signature;
    snprintf(name, sizeof name, "RSA-%zu-PSS-verify", bits);
    compare("reuse", name, hash_size, run, &f, 0, 0);
    f.op = encrypt_oaep;
    openssl_call(&f, ciphertext);
    snprintf(name, sizeof name, "RSA-%zu-OAEP-encrypt", bits);
    compare_checked("reuse", name, hash_size, run, &f, modulus_size, 0, check_output);
    f.op = decrypt_oaep;
    f.input = ciphertext;
    snprintf(name, sizeof name, "RSA-%zu-OAEP-decrypt", bits);
    compare_checked("reuse", name, hash_size, run, &f, modulus_size, 0, check_output);
    f.prepared = NULL;
    f.op = verify_pss;
    f.input = signature;
    snprintf(name, sizeof name, "RSA-%zu-PSS-verify-raw", bits);
    compare("reuse", name, hash_size, run, &f, 0, 0);
    f.op = encrypt_oaep;
    snprintf(name, sizeof name, "RSA-%zu-OAEP-encrypt-raw", bits);
    compare_checked("reuse", name, hash_size, run, &f, modulus_size, 0, check_output);
    free(prepared);
    if (bits == 2048) {
        f.op = generate;
        compare_checked("single", "RSA-2048-keygen", 0, run, &f, 9 * modulus_size / 2, 1, check_generated);
    }
    EVP_PKEY_free(key);
    OPENSSL_cleanse(params, sizeof params);
}

int main(void) {
    benchmark_header();
    measure_key(256);
    measure_key(384);
    measure_key(512);
    return 0;
}
