#include "system.h"
#include <stdint.h>

// Like the reference counts, these lists belong to a single runtime thread.
// Each list holds only pages with room for another object of its size class.
#ifdef JVAV_FREESTANDING
enum { page_bytes = 4096, smallest_slot = 64, class_count = 5 };
#else
enum { page_bytes = 65536, smallest_slot = 64, class_count = 7 };
#endif

typedef union slot_header {
    struct jvav_page* page;
    union slot_header* next;
} slot_header;

typedef struct jvav_page {
    struct jvav_page* previous;
    struct jvav_page* next;
    slot_header* recycled;
    size_t live;
    size_t capacity;
    size_t mapping_bytes;
    size_t size_class;
    _Alignas(slot_header) unsigned char slots[];
} jvav_page;

_Static_assert(smallest_slot >= sizeof(slot_header), "Slot header must fit in the smallest slot");
_Static_assert(smallest_slot % _Alignof(slot_header) == 0, "Each slot must preserve header alignment");
_Static_assert((smallest_slot << (class_count - 1)) <= page_bytes - sizeof(jvav_page),
               "Every size class must fit at least one object per page");

static jvav_page* available[class_count];

static void add_available(jvav_page* page) {
    jvav_page** head = &available[page->size_class];
    page->previous = NULL;
    page->next = *head;
    if (*head) (*head)->previous = page;
    *head = page;
}

static void remove_available(jvav_page* page) {
    if (page->previous) page->previous->next = page->next;
    else available[page->size_class] = page->next;
    if (page->next) page->next->previous = page->previous;
}

static slot_header* allocate_slot(size_t bytes) {
    size_t size_class = 0;
    size_t slot_bytes = smallest_slot;
    while (size_class < class_count && slot_bytes < bytes) {
        ++size_class;
        slot_bytes *= 2;
    }

    // Large objects occupy a dedicated mapping and never enter a free list.
    if (size_class == class_count) {
        if (bytes > SIZE_MAX - sizeof(jvav_page)) jvav_rt_abort();
        jvav_page* page = jvav_rt_map(sizeof(jvav_page) + bytes);
        page->size_class = size_class;
        page->mapping_bytes = sizeof(jvav_page) + bytes;
        slot_header* slot = (void*)page->slots;
        slot->page = page;
        return slot;
    }

    jvav_page* page = available[size_class];
    if (!page) {
        page = jvav_rt_map(page_bytes);
        page->size_class = size_class;
        page->mapping_bytes = page_bytes;
        page->capacity = (page_bytes - sizeof(jvav_page)) / slot_bytes;
        page->live = 0;
        page->recycled = NULL;
        add_available(page);
    }

    // When all recycled slots have been reused, live is the next unused slot.
    slot_header* slot;
    if (page->recycled) {
        slot = page->recycled;
        page->recycled = slot->next;
    } else {
        slot = (void*)(page->slots + page->live * slot_bytes);
    }
    if (++page->live == page->capacity) remove_available(page);
    slot->page = page;
    return slot;
}

void* jvav_default_allocate(size_t bytes, size_t alignment) {
    if (!alignment || (alignment & (alignment - 1))) jvav_rt_abort();
    if (!bytes) return NULL;
    const size_t padding = alignment > _Alignof(slot_header) ? sizeof(slot_header*) + alignment - 1 : 0;
    if (bytes > SIZE_MAX - sizeof(slot_header) - padding) jvav_rt_abort();
    slot_header* slot = allocate_slot(sizeof(slot_header) + padding + bytes);
    if (!padding) return slot + 1;

    // Only over-aligned allocations need a second word to recover the slot.
    unsigned char* start = (unsigned char*)(slot + 1) + sizeof(slot_header*);
    const size_t offset = (-(uintptr_t)start) & (alignment - 1);
    slot_header** result = (void*)(start + offset);
    result[-1] = slot;
    return result;
}

void jvav_default_deallocate(void* address, size_t bytes, size_t alignment) {
    (void)bytes;
    if (!address) return;
    slot_header* slot = alignment > _Alignof(slot_header) ? ((slot_header**)address)[-1] : (slot_header*)address - 1;
    jvav_page* page = slot->page;
    if (page->size_class == class_count) {
        jvav_rt_unmap(page, page->mapping_bytes);
        return;
    }
    if (page->live == page->capacity) add_available(page);
    if (--page->live == 0) {
        remove_available(page);
        jvav_rt_unmap(page, page->mapping_bytes);
        return;
    }
    slot->next = page->recycled;
    page->recycled = slot;
}
