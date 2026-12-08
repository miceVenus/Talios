#ifndef TALIOS_VM_OBJECT_H
#define TALIOS_VM_OBJECT_H

#include "vma.h"

struct file;
struct Page;

void vm_cache_init(void);
unsigned int vm_reclaim_cache(unsigned int target);

/* Get a reference before replacing an overlapping MAP_FIXED mapping.
 * Link transfers that reference to the new VMA; put releases it on failure. */
struct vm_object *vm_object_get(struct file *filp);
void vm_object_put(struct vm_object *obj);

/* Called with the VM lock held to stabilize mappings and their aliases. */
void vm_object_link(vm_area_struct *vma);
/* A split or cloned VMA acquires a separate reference to its copied object. */
void vm_object_attach(vm_area_struct *vma);
void vm_object_detach(vm_area_struct *vma);

/* Trim uses object byte offsets; sync takes virtual addresses in vma. */
void vm_object_trim(struct vm_object *obj, unsigned long start, unsigned long end);
int vm_object_sync(vm_area_struct *vma, unsigned long start, unsigned long end);

/* On success the caller owns a frame reference and may transfer it to a PTE. */
int vm_object_get_page(vm_area_struct *vma, unsigned long addr, int writing,
                       int fault, struct Page **out);

#endif
