#ifndef TALIOS_MEMORY_INTERNAL_H
#define TALIOS_MEMORY_INTERNAL_H

#include "memory_types.h"

/* Initialize zones and free lists after reserving kernel and boot metadata. */
void buddy_init(void);

/* Available Normal-zone pages, including idle pages in per-CPU pools. */
unsigned long buddy_free_normal_pages(void);

/* VM transfers the frame back to the allocator after the final page_put(). */
void buddy_release_vm_page(struct Page *page);

#endif
