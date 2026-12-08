#ifndef TALIOS_MEMORY_H
#define TALIOS_MEMORY_H

#include "page.h"
#include "include/mman.h"

struct Page;
struct SlabCache;
struct LocalMemManager;
struct file;

/* The boot CPU initializes Buddy, Slab and VM in dependency order. */
void memory_init(void);
unsigned long vm_cpu_init(void);
/* At mount, look for a swap extent immediately after the FAT32 volume. */
void swap_init(unsigned long volume_sectors);

/* Counts use 4 KiB pages, rounded up to a buddy order. Return the original
 * allocation head and a count of the same order to free an exclusive block. */
struct Page *alloc_page(int zone, int count, unsigned long attrs);
int free_page(struct Page *page, int count);
/* Convenience for requests expressed in contiguous 2 MiB units. */
struct Page *alloc_page_big(int zone, int blocks, unsigned long attrs);
/* The caller owns a live frame for the duration of this lookup. */
unsigned long page_phys_addr(const struct Page *page);

/* kmalloc returns immediately usable kernel storage or NULL. kfree accepts
 * its live objects and returns 1 on success. Pass 0 for reserved flags. */
void *kmalloc(unsigned long size, unsigned long flags);
unsigned int kfree(void *object);

/* Objects from a dedicated cache must be returned to that same cache.
 * Callbacks run outside its lock with the argument supplied to alloc/free.
 * A constructor returns its initialized slot, or NULL to return the slot
 * unused. The destructor runs only when a constructed object is freed.
 * The final create argument is reserved; pass 0. */
struct SlabCache *slab_cache_create(unsigned long object_size,
                                    void *(*constructor)(void *object, unsigned long arg),
                                    void *(*destructor)(void *object, unsigned long arg),
                                    unsigned long arg);
void *slab_cache_alloc(struct SlabCache *cache, unsigned long arg);
int slab_cache_free(struct SlabCache *cache, void *object, unsigned long arg);
/* The owner must quiesce users before destruction. Live slots prevent it. */
int slab_cache_destroy(struct SlabCache *cache);

/* Task ownership: create/fork return one reference; CLONE_VM takes another.
 * The boot address space has kernel lifetime. mm_root returns a CR3 value. */
extern struct LocalMemManager kernel_mm;
int mm_init_kernel(unsigned long addr_limit);
struct LocalMemManager *mm_create(void);
struct LocalMemManager *mm_fork(struct LocalMemManager *source);
void mm_get(struct LocalMemManager *mm);
void mm_put(struct LocalMemManager *mm);
unsigned long mm_root(const struct LocalMemManager *mm);

/* Borrow the executable file and map its flat image and demand-zero stack.
 * On success result owns one mm reference; on failure it is untouched. */
int mm_create_flat_image(struct file *image, unsigned long base,
                         unsigned long stack_top, unsigned long heap_start,
                         struct LocalMemManager **result);

/* Mapping success reserves an address range. Faults supply its physical
 * pages on demand. VM and file operations can sleep, including during
 * writeback or reclaim. vm_map/vm_brk return an address or a negative errno. */
unsigned long vm_map(struct LocalMemManager *mm, struct file *filp, unsigned long addr,
                     unsigned long len, unsigned long prot, unsigned long flags,
                     unsigned long offset);
unsigned long vm_brk(struct LocalMemManager *mm, unsigned long addr);
long vm_unmap(struct LocalMemManager *mm, unsigned long addr, unsigned long len);
long vm_sync(struct LocalMemManager *mm, unsigned long addr, unsigned long len);
int vm_handle_page_fault(struct LocalMemManager *mm, unsigned long addr, unsigned long error);

/* Copy one page-sized span at a time. A nonzero write copies into user
 * memory. Failure on a later page leaves earlier spans copied. */
int vm_copy_user(void *user, void *kernel, unsigned long len, int write);
/* Length excludes the terminator; size means no NUL within the limit,
 * and -1 means part of the required range could not be read. */
long strnlen_user(const char *src, unsigned long size);

/* Ordinary file I/O shares contents and writeback with mapped file pages.
 * vm_file_io returns the bytes transferred, or a negative errno if none
 * could be transferred due to an error. */
int vm_file_io(struct file *filp, char *buf, unsigned long count, int write);
long vm_file_seek(struct file *filp, long offset, int whence);
int vm_file_truncate(struct file *filp);

// InitMemory
// alloc_page
// free_page
// alloc_page_big
// free_pag
// kmalloc
// kfree
#endif
