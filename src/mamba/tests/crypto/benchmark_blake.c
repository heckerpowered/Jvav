// Use benchmark/run.py --driver benchmark_blake.c --source blake.jvav.
#include "timing.h"

extern int run_blake2(byte *, size_t, const byte *, size_t, const byte *, size_t, size_t, int);

static byte message[1 << 20];

struct digest_input {
    const EVP_MD *algorithm;
    EVP_MD_CTX *context;
    size_t bytes;
    unsigned length;
    int variant;
};

static void digest(const void *input, bool jvav, byte *out, unsigned calls) {
    const struct digest_input *d = input;
    unsigned size;
    for (unsigned i = 0; i < calls; i++) {
        if (jvav) {
            check(run_blake2(out, d->length, message, d->bytes, NULL, 0, 0, d->variant));
        } else if (d->context) {
            check(EVP_DigestInit_ex(d->context, d->algorithm, NULL) == 1);
            check(EVP_DigestUpdate(d->context, message, d->bytes) == 1);
            check(EVP_DigestFinal_ex(d->context, out, &size) == 1 && size == d->length);
        } else {
            check(EVP_Digest(message, d->bytes, out, &size, d->algorithm, NULL) == 1 && size == d->length);
        }
    }
}

int main(void) {
    const size_t lengths[] = {0, 32, 64, 256, 1024, 4096, 16384, sizeof(message)};
    const char *names[] = {"BLAKE2B-512", "BLAKE2S-256"};
    const EVP_MD *algorithms[] = {EVP_blake2b512(), EVP_blake2s256()};
    for (size_t i = 0; i < sizeof(message); i++) message[i] = i % 251;
    benchmark_header();
    for (int variant = 0; variant < 2; variant++) {
        struct digest_input in = {.algorithm = algorithms[variant], .bytes = 16384, .variant = variant, .length = variant ? 32 : 64};
        compare("single", names[variant], in.bytes, digest, &in, in.length, 0);
        EVP_MD *algorithm = EVP_MD_fetch(NULL, names[variant], NULL);
        in.context = EVP_MD_CTX_new();
        check(algorithm && in.context);
        in.algorithm = algorithm;
        for (size_t n = 0; n < countof(lengths); n++) {
            in.bytes = lengths[n];
            compare("digests", names[variant], in.bytes, digest, &in, in.length, 0);
        }
        EVP_MD_CTX_free(in.context);
        EVP_MD_free(algorithm);
    }
}
