#ifndef TALIOS_VMA_H
#define TALIOS_VMA_H

#include "utils/list.h"

#define USER_LIMIT 0x0000800000000000UL
#define DEFAULT_MMAP_BASE 0x0000004000000000UL

struct LocalMemManager;
struct vm_object;

/* One page-aligned [start, end) in vm_mm. list orders areas by start;
 * object_link groups all aliases of the backing object's byte range. */
typedef struct vm_area_struct {
    struct List list, object_link;
    struct LocalMemManager *vm_mm;
    /* virtual memory area [start, end)*/
    unsigned long start, end;
    unsigned long prot, mmap_flags;
    unsigned long flags;          /* Internal properties such as VM_HEAP. */
    unsigned long file_offset;    /* Object offset corresponding to start. */
    struct vm_object *object;
#ifdef TALIOS_EXPERIMENT
    unsigned long cow_allocations;
#endif
} vm_area_struct;

void vma_init(struct LocalMemManager *mm);
void vma_destroy_all(struct LocalMemManager *mm);
int vma_clone_all(struct LocalMemManager *src, struct LocalMemManager *dst);

/* Return the first VMA with vm_end > addr, or NULL. */
vm_area_struct *vma_find(struct LocalMemManager *mm, unsigned long addr);
int vma_insert(struct LocalMemManager *mm, vm_area_struct *area);
int vma_valid_range(unsigned long start, unsigned long len);
int vma_range_free(struct LocalMemManager *mm, unsigned long start, unsigned long len);
unsigned long vma_find_gap(struct LocalMemManager *mm, unsigned long len);

#endif
