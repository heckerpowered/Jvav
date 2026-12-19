#include "object.h"

_Static_assert(sizeof(jvav_object) == 4 * sizeof(size_t) && offsetof(jvav_object, bytes) == sizeof(jvav_object),
               "LLVM class fields and literal bytes follow four native words");

typedef struct {
    void* data;
    size_t length;
    void (*destroy)(void*, size_t);
} owned_region;

static jvav_object* allocate_object(size_t bytes, size_t length, size_t child_stride) {
    void* storage = jvav_rt_allocate(bytes, _Alignof(jvav_object));
    if (!storage || (uintptr_t)storage % _Alignof(jvav_object)) jvav_rt_abort();
    jvav_object* result = storage;
    result->allocation_bytes = bytes;
    result->references = 1;
    result->length = length;
    result->child_stride = child_stride;
    return result;
}

jvav_object* jvav_rt_allocate_object(size_t length, size_t stride, size_t child_stride) {
    if (!stride || length > (SIZE_MAX - sizeof(jvav_object)) / stride) jvav_rt_abort();
    return allocate_object(sizeof(jvav_object) + length * stride, length, child_stride);
}

// LLVM lays out the owned references first, in declaration order. The
// remaining fields are plain data and need no work during destruction.
jvav_object* jvav_rt_class(size_t bytes, size_t references) {
    if (bytes < sizeof(jvav_object) || references > (bytes - sizeof(jvav_object)) / sizeof(jvav_object*))
        jvav_rt_abort();
    jvav_object* object = allocate_object(bytes, references, sizeof(jvav_object*));
    // A constructor can throw before initializing all of the references.
    for (size_t i = 0; i < references; ++i) {
        jvav_object* empty = NULL;
        copy_bytes(object->bytes + i * sizeof(empty), &empty, sizeof(empty));
    }
    return object;
}

jvav_object* jvav_rt_own_region(void* data, size_t length, void (*destroy)(void*, size_t)) {
    jvav_object* owner = jvav_rt_allocate_object(1, sizeof(owned_region), SIZE_MAX);
    const owned_region region = { data, length, destroy };
    copy_bytes(owner->bytes, &region, sizeof(region));
    return owner;
}

void jvav_rt_retain(jvav_object* value) {
    if (!value || !value->allocation_bytes) return;
    if (value->references == SIZE_MAX) jvav_rt_abort();
    ++value->references;
}

void jvav_rt_release(jvav_object* value) {
    if (!value || !value->allocation_bytes || --value->references) return;
    if (value->child_stride == SIZE_MAX) {
        owned_region region;
        copy_bytes(&region, value->bytes, sizeof(region));
        region.destroy(region.data, region.length);
    } else if (value->child_stride == SIZE_MAX - 1) {
        jvav_rt_vector_destroy(value);
    } else if (value->child_stride) {
        for (size_t i = value->length; i != 0; --i) {
            jvav_object* child;
            copy_bytes(&child, value->bytes + (i - 1) * value->child_stride, sizeof(child));
            jvav_rt_release(child);
        }
    }
    jvav_rt_deallocate(value, value->allocation_bytes, _Alignof(jvav_object));
}

jvav_object* jvav_rt_array(int32_t count, uint64_t stride, int32_t references) {
    if (count < 0 || stride >= SIZE_MAX - 1 || (references && stride < sizeof(jvav_object*))) jvav_rt_abort();
    return jvav_rt_allocate_object((size_t)count, (size_t)stride, references ? (size_t)stride : 0);
}

// The span in std.io.buffer borrows this object's payload. Zero the whole
// range because recycled slots can contain bytes from a previous owner.
jvav_object* jvav_io_storage(size_t capacity, uint8_t** data) {
    jvav_object* storage = jvav_rt_allocate_object(capacity, 1, 0);
    for (size_t i = 0; i < capacity; ++i) storage->bytes[i] = 0;
    *data = storage->bytes;
    return storage;
}

int32_t jvav_rt_array_length(const jvav_object* array) {
    return array ? (int32_t)array->length : 0;
}

unsigned char* jvav_rt_array_at(jvav_object* array, int32_t index, uint64_t stride) {
    if (!array || index < 0 || (size_t)index >= array->length) jvav_rt_abort();
    return array->bytes + (size_t)index * (size_t)stride;
}
