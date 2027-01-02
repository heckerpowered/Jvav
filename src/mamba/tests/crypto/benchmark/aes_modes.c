#include "timing.h"

// Public fixtures only. All comparisons include setup of a fresh key schedule or EVP context.
extern size_t run_aes_mode(byte *dst, size_t size, const byte *key, size_t nk, const byte *iv, size_t ni, const byte *aad, size_t na, const byte *src, size_t n, int op);

enum mode { CBC = 0, KW = 2, KWP = 4, XTS = 6, GCM_SIV = 8 };

struct operation {
    const EVP_CIPHER *cipher;
    enum mode mode;
    bool decrypt;
    const byte *key, *iv, *aad, *input;
    int input_size, output_size, message_size;
};

static void batch(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct operation *op = input;
    int key_size = EVP_CIPHER_get_key_length(op->cipher);
    int iv_size = op->iv ? EVP_CIPHER_get_iv_length(op->cipher) : 0;
    int aad_size = op->aad ? 13 : 0;
    bool unpad = op->mode == KWP && op->decrypt;
    if (jvav) {
        size_t expected = unpad ? op->message_size : 1;
        for (unsigned i = 0; i < calls; i++)
            check(run_aes_mode(out, op->output_size, op->key, key_size, op->iv, iv_size, op->aad, aad_size, op->input, op->input_size, op->mode + op->decrypt) == expected);
        return;
    }
    for (unsigned i = 0; i < calls; i++) {
        EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
        check(ctx);
        if (op->mode == KW || op->mode == KWP) EVP_CIPHER_CTX_set_flags(ctx, EVP_CIPHER_CTX_FLAG_WRAP_ALLOW);
        check(EVP_CipherInit_ex2(ctx, op->cipher, op->key, op->iv, !op->decrypt, NULL));
        if (op->mode == CBC) check(EVP_CIPHER_CTX_set_padding(ctx, 0));
        int length = op->input_size, written = 0, final_length = 0;
        if (op->mode == GCM_SIV) {
            if (op->decrypt) {
                length -= 16;
                check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_SET_TAG, 16, (void *)(op->input + length)));
            }
            check(EVP_CipherUpdate(ctx, NULL, &written, op->aad, aad_size));
        }
        byte final[EVP_MAX_BLOCK_LENGTH];
        check(EVP_CipherUpdate(ctx, out, &written, op->input, length));
        check(EVP_CipherFinal_ex(ctx, final, &final_length) && final_length == 0);
        if (op->mode == GCM_SIV && !op->decrypt) {
            check(written == op->message_size);
            check(EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_AEAD_GET_TAG, 16, out + written));
            written += 16;
        }
        if (unpad) {
            // Jvav KWP returns a length and a zero-padded output buffer.
            check(written == op->message_size);
            memset(out + written, 0, op->output_size - written);
        } else check(written == op->output_size);
        EVP_CIPHER_CTX_free(ctx);
    }
}

static void exercise(const EVP_CIPHER *cipher, enum mode mode, const char *name, int size, bool measure) {
    byte key[64], iv[16], aad[13], message[16384], ciphertext[sizeof message + 32], out[sizeof ciphertext];
    for (size_t i = 0; i < sizeof key; i++) key[i] = (byte)(11 * i + 7);
    for (size_t i = 0; i < sizeof iv; i++) iv[i] = (byte)(size + i);
    for (size_t i = 0; i < sizeof aad; i++) aad[i] = (byte)(2 * i + 1);
    for (size_t i = 0; i < sizeof message; i++) message[i] = (byte)(37 * i + 3);
    int encrypted_size = size;
    if (mode == KW || mode == KWP) encrypted_size = (size + 15) & ~7;
    if (mode == GCM_SIV) encrypted_size += 16;
    struct operation op = {
        cipher, mode, false, key, mode == KW || mode == KWP ? NULL : iv,
        mode == GCM_SIV ? aad : NULL, message, size, encrypted_size, size,
    };
    batch(&op, false, ciphertext, 1);
    batch(&op, true, out, 1);
    check(!memcmp(ciphertext, out, encrypted_size));
    char label[64];
    if (measure) {
        snprintf(label, sizeof label, "%s-encrypt", name);
        compare("single", label, size, batch, &op, encrypted_size, 0);
    }
    op.decrypt = true;
    op.input = ciphertext;
    op.input_size = encrypted_size;
    op.output_size = mode == KWP ? encrypted_size - 8 : size;
    batch(&op, true, out, 1);
    check(!memcmp(message, out, size));
    memset(out, 0, sizeof out);
    batch(&op, false, out, 1);
    check(!memcmp(message, out, size));
    if (measure) {
        snprintf(label, sizeof label, "%s-decrypt", name);
        compare("single", label, size, batch, &op, op.output_size, 0);
    }
}

int main(void) {
    static const struct { enum mode mode; const char *suffix; int bytes; } cases[] = {
        { CBC, "CBC", 1024 }, { KW, "WRAP", 32 }, { KWP, "WRAP-PAD", 23 },
        { XTS, "XTS", 4096 }, { GCM_SIV, "GCM-SIV", 16384 },
    };
    static const int boundaries[] = { 1, 7, 8, 9, 15, 16, 17, 23, 24, 25, 31, 32, 33, 48, 63, 64, 65, 127, 128, 129, 255, 256, 257, 511, 512, 513, 4095 };
    benchmark_header();
    for (size_t i = 0; i < countof(cases); i++) {
        enum mode mode = cases[i].mode;
        for (int bits = 128; bits <= 256; bits += 64) {
            if (bits == 192 && (mode == XTS || mode == GCM_SIV)) continue;
            char name[48];
            snprintf(name, sizeof name, "AES-%d-%s", bits, cases[i].suffix);
            EVP_CIPHER *cipher = EVP_CIPHER_fetch(NULL, name, NULL);
            if (!cipher && mode == GCM_SIV) {
                fprintf(stderr, "%s unavailable in this OpenSSL provider, skipped\n", name);
                ERR_clear_error();
                continue;
            }
            check(cipher);
            int count = 0;
            for (size_t j = 0; j < countof(boundaries); j++) {
                int n = boundaries[j];
                if (mode == CBC && n % 16) continue;
                if (mode == KW && (n < 16 || n % 8)) continue;
                if (mode == XTS && n < 16) continue;
                exercise(cipher, mode, name, n, false);
                count++;
            }
            if (mode == XTS) {
                // Force ciphertext stealing immediately after eight full blocks.
                // The final pair must use the tweak returned by crypt_blocks.
                for (int tail = 1; tail < 16; tail++) exercise(cipher, mode, name, 9 * 16 + tail, false);
                exercise(cipher, mode, name, 4097, false);
                count += 16;
            }
            fprintf(stderr, "%s matched OpenSSL for %d boundary lengths in both directions\n", name, count);
            exercise(cipher, mode, name, cases[i].bytes, true);
            EVP_CIPHER_free(cipher);
        }
    }
    return 0;
}
