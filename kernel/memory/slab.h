#ifndef TALIOS_SLAB_H
#define TALIOS_SLAB_H

#include "spin_lock.h"

struct Page;
struct SlabCache;

/* One physically contiguous block divided into object slots. */
struct Slab {
    struct SlabCache *owner;
    struct List list;
    struct Page *page;
    void *base;
    unsigned long *slot_bitmap;
    unsigned long free_slots;
    unsigned long slot_count;
    unsigned int order;
};

struct SlabCache {
    unsigned long object_size;  /* Aligned stride between slots. */
    unsigned long total_free;
    unsigned long total_in_use;
    void *(*constructor)(void *object, unsigned long arg);
    void *(*destructor)(void *object, unsigned long arg);
    struct Slab *first_slab;    /* First data-bearing slab in the circular list. */
    unsigned int preferred_order;
    unsigned int min_order;
    unsigned int is_kmalloc;
    SpinLock_T lock;
};

void slab_init(void);

#endif
