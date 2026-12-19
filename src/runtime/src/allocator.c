#include "system.h"

// Keep both defaults in one archive member. A program providing the pair
// needs neither this member nor the page pool unless it calls it explicitly.
void* jvav_rt_allocate(size_t bytes, size_t alignment) {
    return jvav_default_allocate(bytes, alignment);
}

void jvav_rt_deallocate(void* address, size_t bytes, size_t alignment) {
    jvav_default_deallocate(address, bytes, alignment);
}
