#pragma once
#include "system.h"
#include <stdint.h>

// String and array handles share ownership. An array of handles takes one
// reference per element, including repeated occurrences of the same value.
typedef struct {
    // Total size passed to the allocator. Zero denotes an immortal literal.
    size_t allocation_bytes;
    size_t references;
    size_t length;
    // Zero for plain elements, SIZE_MAX for a native resource, SIZE_MAX-1 for a vector, otherwise
    // the distance between owned references in the payload.
    size_t child_stride;
    unsigned char bytes[];
} jvav_object;

// The source and destination must not overlap.
static inline void copy_bytes(void* destination, const void* source, size_t count) {
    unsigned char* out = destination;
    const unsigned char* in = source;
    for (size_t i = 0; i < count; ++i) out[i] = in[i];
}

jvav_object* jvav_rt_allocate_object(size_t length, size_t stride, size_t child_stride);

// The final reference releases the external byte range exactly once.
jvav_object* jvav_rt_own_region(void* data, size_t length, void (*destroy)(void*, size_t));

void jvav_rt_retain(jvav_object* value);
void jvav_rt_release(jvav_object* value);
void jvav_rt_vector_destroy(jvav_object* value);
