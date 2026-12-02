#ifndef TALIOS_MMAP_H
#define TALIOS_MMAP_H
#include "../include/mman.h"
#include "vma.h"

struct LocalMemManager *mm_create(void);
struct LocalMemManager *mm_fork(struct LocalMemManager *source);
void mm_put(struct LocalMemManager *mm);
void vm_init(void);
unsigned long vm_cpu_init(void);
void vm_lock(struct LocalMemManager *mm);
void vm_unlock(struct LocalMemManager *mm);
void vm_layout_lock(void);
void vm_layout_unlock(void);
void vm_lock_mask(unsigned long mask);
void vm_unlock_mask(unsigned long mask);
unsigned long vm_lock_range(struct LocalMemManager *mm, unsigned long start, unsigned long end);
void vm_unlock_range(unsigned long mask);
struct Page *vm_new_data_page(int fault);
void vm_cache_init(void);
unsigned int vm_reclaim_cache(unsigned int target);
int vm_age_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page);
void vm_drop_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page);
long vm_file_seek(file *filp, long offset, int whence);
void vm_writeprotect(struct LocalMemManager *mm, unsigned long addr, struct Page *page);
void vm_unmap_pages(struct LocalMemManager *mm, unsigned long start, unsigned long end);

unsigned long vm_map(struct LocalMemManager *mm, file *filp, unsigned long addr,
                     unsigned long len, unsigned long prot, unsigned long flags,
                     unsigned long offset);
long vm_unmap(struct LocalMemManager *mm, unsigned long addr, unsigned long len);
long vm_sync(struct LocalMemManager *mm, unsigned long addr, unsigned long len);
unsigned long vm_brk(struct LocalMemManager *mm, unsigned long addr);

/* Layout changes affecting aliases hold the layout lock and the affected mm shards. */
void vm_object_attach(vm_area_struct *vma);
void vm_object_detach(vm_area_struct *vma);
int vm_copy_user(void *user, void *kernel, unsigned long len, int write);
int vm_backing_page(vm_area_struct *vma, unsigned long addr, int writing, int fault,
                    struct Page **page);
int vm_file_io(file *filp, char *buf, unsigned long count, int write);
int vm_file_truncate(file *filp);
#endif
