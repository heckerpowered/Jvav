#pragma once

#include <stddef.h>

// Mappings are private, writable and aligned for runtime object storage.
// Unmap with the original address and requested byte count.
void* jvav_rt_map(size_t bytes);
void jvav_rt_unmap(void* address, size_t bytes);
_Noreturn void jvav_rt_abort(void);

// The LLVM backend can supply this pair from std.memory.resource.heap.
// Deallocation receives the original size and power-of-two alignment in bytes.
void* jvav_rt_allocate(size_t bytes, size_t alignment);
void jvav_rt_deallocate(void* address, size_t bytes, size_t alignment);

void* jvav_default_allocate(size_t bytes, size_t alignment);
void jvav_default_deallocate(void* address, size_t bytes, size_t alignment);
