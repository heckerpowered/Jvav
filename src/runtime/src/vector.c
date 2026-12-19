#include "object.h"

typedef void* (*allocate_elements)(void*, size_t);
typedef void (*release_elements)(void*, void*, size_t);

typedef struct {
    void* allocator;
    allocate_elements allocate;
    release_elements deallocate;
    unsigned char* data;
    size_t stride;
    size_t alignment;
    size_t size;
    size_t capacity;
    size_t version;
    int resizing;
} vector_storage;

static vector_storage* storage(jvav_object* owner) {
    if (!owner || owner->child_stride != SIZE_MAX - 1) jvav_rt_abort();
    vector_storage* v = (void*)owner->bytes;
    if (v->resizing) jvav_rt_abort();
    return v;
}

jvav_object* jvav_rt_vector(size_t stride, size_t alignment, size_t state_bytes, size_t state_alignment,
                            allocate_elements allocate, release_elements deallocate) {
    if (!stride || !alignment || !state_alignment || (state_alignment & (state_alignment - 1)) ||
        state_alignment > SIZE_MAX - sizeof(vector_storage) ||
        state_bytes > SIZE_MAX - sizeof(vector_storage) - state_alignment) jvav_rt_abort();
    // Keep the allocator at a stable address even when element storage moves.
    const size_t bytes = sizeof(vector_storage) + state_alignment - 1 + state_bytes;
    jvav_object* owner = jvav_rt_allocate_object(bytes, 1, SIZE_MAX - 1);
    unsigned char* state = owner->bytes + sizeof(vector_storage);
    state += (-(uintptr_t)state) & (state_alignment - 1);
    vector_storage* v = (void*)owner->bytes;
    *v = (vector_storage){ state, allocate, deallocate, NULL, stride, alignment, 0, 0, 0, 0 };
    return owner;
}

void* jvav_rt_vector_allocator(jvav_object* owner) { return storage(owner)->allocator; }
size_t jvav_rt_vector_size(jvav_object* owner) { return storage(owner)->size; }
size_t jvav_rt_vector_capacity(jvav_object* owner) { return storage(owner)->capacity; }
size_t jvav_rt_vector_version(jvav_object* owner) { return storage(owner)->version; }

void jvav_rt_vector_reserve(jvav_object* owner, size_t count) {
    vector_storage* v = storage(owner);
    if (count <= v->capacity) return;
    if (count > SIZE_MAX / v->stride) jvav_rt_abort();
    v->resizing = 1;
    unsigned char* next = v->allocate(v->allocator, count);
    if (!next || (uintptr_t)next % v->alignment) jvav_rt_abort();
    if (v->data) {
        copy_bytes(next, v->data, v->size * v->stride);
        v->deallocate(v->allocator, v->data, v->capacity);
    }
    v->data = next;
    v->capacity = count;
    v->resizing = 0;
}

void* jvav_rt_vector_at(jvav_object* owner, size_t index) {
    vector_storage* v = storage(owner);
    if (index >= v->size) jvav_rt_abort();
    return v->data + index * v->stride;
}

void* jvav_rt_vector_append(jvav_object* owner) {
    vector_storage* v = storage(owner);
    if (v->size == v->capacity) {
        const size_t limit = SIZE_MAX / v->stride;
        if (v->size == limit) jvav_rt_abort();
        size_t next = v->capacity ? v->capacity : 1;
        if (v->capacity) next = next > limit / 2 ? limit : next * 2;
        jvav_rt_vector_reserve(owner, next);
    }
    ++v->version;
    return v->data + v->stride * v->size++;
}

void* jvav_rt_vector_pop(jvav_object* owner) {
    vector_storage* v = storage(owner);
    if (!v->size) jvav_rt_abort();
    ++v->version;
    return v->data + v->stride * --v->size;
}

void jvav_rt_vector_clear(jvav_object* owner) {
    vector_storage* v = storage(owner);
    if (v->size) ++v->version;
    v->size = 0;
}

void jvav_rt_vector_destroy(jvav_object* owner) {
    vector_storage* v = storage(owner);
    v->resizing = 1;
    if (v->data) v->deallocate(v->allocator, v->data, v->capacity);
}
