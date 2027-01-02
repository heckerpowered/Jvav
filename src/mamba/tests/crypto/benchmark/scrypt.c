#include "timing.h"

// Measure complete one-shot derivations, including allocation and cleanup.
extern int run_scrypt(byte *dst, size_t length, const byte *password, size_t password_length, const byte *salt, size_t salt_length, uint32_t n, uint32_t r, uint32_t p, size_t memory);

struct derivation {
    uint32_t n, r, p;
};

static void derive(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct derivation *kdf = input;
    static const char password[] = "public test fixture";
    static const byte salt[] = "0123456789abcdef";
    const size_t memory = 256u << 20;
    if (jvav) {
        for (unsigned i = 0; i < calls; i++)
            check(run_scrypt(out, 32, (const byte *)password, sizeof password - 1, salt, sizeof salt - 1, kdf->n, kdf->r, kdf->p, memory) == 1);
    } else {
        for (unsigned i = 0; i < calls; i++)
            check(EVP_PBE_scrypt(password, sizeof password - 1, salt, sizeof salt - 1, kdf->n, kdf->r, kdf->p, memory, out, 32) == 1);
    }
}

int main(void) {
    // Match the first two profiles' N*r*p while varying the table size.
    // The last profile uses the default costs of scrypt.derive_key.
    const struct derivation cases[] = {
        {1024, 8, 16},
        {16384, 8, 1},
        {131072, 8, 1},
    };
    benchmark_header();
    for (size_t i = 0; i < countof(cases); i++) {
        const struct derivation *kdf = &cases[i];
        char name[64];
        snprintf(name, sizeof name, "scrypt-N%u-r%u-p%u", kdf->n, kdf->r, kdf->p);
        compare("single", name, 32, derive, kdf, 32, 1);
    }
    return 0;
}
