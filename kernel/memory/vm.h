#ifndef TALIOS_VM_H
#define TALIOS_VM_H

#include "memory.h"

void vm_init(void);
/* Sleepable lock shared by VMA layout, page-table edits and reclaim. */
void vm_lock(void);
void vm_unlock(void);

/* The returned frame owns one reference. allow_reserve permits a hardware
 * fault or page-in to consume memory kept for forward progress. */
struct Page *vm_new_data_page(int allow_reserve);
/* A new frame carries one reference for its first PTE or backing object.
 * To take another reference, the caller must hold one or hold the lock
 * protecting a live reference. Each owner puts its reference once. */
void page_get(struct Page *page);
void page_put(struct Page *page);

/* Called with the VM lock held. Revocation completes the required remote
 * TLB invalidations before the caller can recycle a previously mapped page. */
void vm_unmap_pages(struct LocalMemManager *mm, unsigned long start, unsigned long end);
void vm_writeprotect(struct LocalMemManager *mm, unsigned long addr, struct Page *page);
int vm_age_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page);
void vm_drop_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page);

#endif
