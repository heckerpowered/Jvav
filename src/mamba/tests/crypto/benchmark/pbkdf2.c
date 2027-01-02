#include "timing.h"
#include <openssl/evp.h>

// Public inputs only. Counting complete calls includes key setup and clearing.
// WinZip AES derives two independent keys and the two-byte verifier at once.
extern int run_pbkdf2(byte *out, size_t length, const byte *password, size_t password_size, const byte *salt, size_t salt_size, uint32_t iterations, int hash);

struct derivation {
    int bits;
    const EVP_MD *digest;
    int salt_bytes;
    int output_bytes;
    int iterations;
};

static void derive(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct derivation *kdf = input;
    static const char password[] = "password";
    static const byte salt[] = "this is the salt";
    const int length = sizeof password - 1;
    if (jvav) {
        for (unsigned i = 0; i < calls; i++)
            check(run_pbkdf2(out, kdf->output_bytes, (const byte *)password, length, salt, kdf->salt_bytes, kdf->iterations, kdf->bits));
    } else {
        for (unsigned i = 0; i < calls; i++)
            check(PKCS5_PBKDF2_HMAC(password, length, salt, kdf->salt_bytes, kdf->iterations, kdf->digest, kdf->output_bytes, out) == 1);
    }
}

int main(void) {
    const struct derivation cases[] = {
        {1, EVP_sha1(), 8, 34, 1000},
        {1, EVP_sha1(), 12, 50, 1000},
        {1, EVP_sha1(), 16, 66, 1000},
        {256, EVP_sha256(), 16, 32, 1000},
        {384, EVP_sha384(), 16, 48, 1000},
        {512, EVP_sha512(), 16, 64, 1000},
        {256, EVP_sha256(), 16, 32, 100000},
        {384, EVP_sha384(), 16, 48, 100000},
        {512, EVP_sha512(), 16, 64, 100000},
    };
    benchmark_header();
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        const struct derivation *kdf = &cases[i];
        char name[64];
        snprintf(name, sizeof name, "PBKDF2-SHA%d-%d", kdf->bits, kdf->iterations);
        compare("single", name, kdf->output_bytes, derive, kdf, kdf->output_bytes, 0);
    }
    return 0;
}
