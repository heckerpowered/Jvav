#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// A null handle is the empty string. All other handles own immutable bytes,
// including embedded zeroes. The generated code passes borrowed arguments to
// these helpers and owns each returned handle.
typedef struct {
    size_t references;
    size_t length;
    unsigned char bytes[];
} jvav_string;

static jvav_string* allocate_string(size_t length) {
    if (length > SIZE_MAX - sizeof(jvav_string)) abort();
    jvav_string* result = malloc(sizeof(jvav_string) + length);
    if (!result) abort();
    result->references = 1;
    result->length = length;
    return result;
}

void jvav_rt_retain(jvav_string* value) {
    if (!value) return;
    if (value->references == SIZE_MAX) abort();
    ++value->references;
}

void jvav_rt_release(jvav_string* value) {
    if (value && --value->references == 0) free(value);
}

jvav_string* jvav_rt_string(const unsigned char* bytes, uint64_t length) {
    if (!length) return NULL;
    if (length > SIZE_MAX) abort();
    jvav_string* result = allocate_string((size_t)length);
    memcpy(result->bytes, bytes, result->length);
    return result;
}

jvav_string* jvav_rt_concat(jvav_string* left, jvav_string* right) {
    if (!left || !right) {
        jvav_string* result = left ? left : right;
        jvav_rt_retain(result);
        return result;
    }
    if (right->length > SIZE_MAX - left->length) abort();
    jvav_string* result = allocate_string(left->length + right->length);
    memcpy(result->bytes, left->bytes, left->length);
    memcpy(result->bytes + left->length, right->bytes, right->length);
    return result;
}

int32_t jvav_rt_equal(const jvav_string* left, const jvav_string* right) {
    if (left == right) return 1;
    if (!left || !right || left->length != right->length) return 0;
    return memcmp(left->bytes, right->bytes, left->length) == 0;
}
