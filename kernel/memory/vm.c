#include "vm_object.h"
#include "vm.h"
#include "vfs.h"
#include "memory_internal.h"
#include "task.h"
#include "errno.h"
#include "cpu.h"
#include "smp.h"
#include "semaphore.h"
#include "swap.h"
#ifdef TALIOS_EXPERIMENT
#include "checks/exp_memory.h"
#include "exp_tlb.h"
#endif

#define PTE_ADDRESS 0x000ffffffffff000UL
#define PF_PRESENT  1UL
#define PF_WRITE    2UL
#define PF_RESERVED 8UL
#define PF_FETCH   16UL

/* Protects VMA layout, page tables and the reclaim list across address spaces. */
static semaphore_t vm_semaphore;
static struct List address_spaces;

static unsigned long nx_flag;

unsigned long vm_cpu_init(void){
    unsigned long nx = 0;
    unsigned int a, b, c, d;
    CPUID(0x80000001, 0, &a, &b, &c, &d);
    if(d & (1U << 20)){
        wrmsr(0xc0000080, rdmsr(0xc0000080) | (1UL << 11));
        nx = PEA_NO_EXEC;
    }
    unsigned long cr0;
    __asm__ volatile("mov %%cr0,%0" : "=r"(cr0));
    __asm__ volatile("mov %0,%%cr0" :: "r"(cr0 | (1UL << 16)) : "memory");
    return nx;
}

void vm_init(void){
    nx_flag = vm_cpu_init();
    semaphore_init(&vm_semaphore, 1);
    ListInit(&address_spaces);
    vma_init(&kernel_mm);
    vm_cache_init();
}

void vm_lock(void){
    semaphore_acquire(&vm_semaphore);
}

void vm_unlock(void){
    semaphore_release(&vm_semaphore);
}

static struct Page *pte_page(unsigned long pte){
    return &MMS.PagesGroup[(pte & PTE_ADDRESS) >> PAGE_4K_SHIFT];
}

static unsigned long *lookup_pte(unsigned long pgd, unsigned long addr, int create){
    unsigned long *table = PHY_TO_VIRT(pgd);
    for(int shift = PAGE_GDT_SHIFT; shift > PAGE_4K_SHIFT; shift -= 9){
        unsigned long *entry = &table[(addr >> shift) & 511];
        if(!*entry && create){
            void *child = kmalloc(PAGE_4K_SIZE, 0);
            if(!child) return NULL;
            memset(child, 0, PAGE_4K_SIZE);
            *entry = VIRT_TO_PHY(child) | PEA_USER_TABLE;
        }
        if(!(*entry & PEA_PRESENT) || (*entry & PEA_PAGE_SIZE)) return NULL;
        table = PHY_TO_VIRT(*entry & PTE_ADDRESS);
    }
    return &table[(addr >> PAGE_4K_SHIFT) & 511];
}

static int map_page_4k(unsigned long pgd, unsigned long addr, struct Page *page, unsigned long flags){
    if(!pgd || !page || addr >= USER_LIMIT || (addr & (PAGE_4K_SIZE - 1))) return -EINVAL;
    unsigned long *pte = lookup_pte(pgd, addr, 1);
    if(!pte) return -ENOMEM;
    if(*pte & PEA_PRESENT) return -EEXIST;
    *pte = page->PhyAddr | flags;
    return 0;
}

static void invalidate(struct LocalMemManager *mm, unsigned long addr){
    smp_invalidate((unsigned long)mm->pgd, addr);
}

void vm_writeprotect(struct LocalMemManager *mm, unsigned long addr, struct Page *page){
    unsigned long *pte = lookup_pte((unsigned long)mm->pgd, addr, 0);
    if(pte && (*pte & PEA_READ_WRITE) && (*pte & PTE_ADDRESS) == page->PhyAddr){
        *pte &= ~PEA_READ_WRITE;
        invalidate(mm, addr);
    }
}

int vm_age_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page){
    unsigned long *pte = lookup_pte((unsigned long)mm->pgd, addr, 0);
    if(!pte || (*pte & (PEA_PRESENT | PTE_ADDRESS)) != (page->PhyAddr | PEA_PRESENT) ||
       !(*pte & PEA_ACCESSED)) 
        return 0;

    __atomic_fetch_and(pte, ~PEA_ACCESSED, __ATOMIC_RELAXED);
    
    invalidate(mm, addr);
    
    return 1;
}

void vm_drop_alias(struct LocalMemManager *mm, unsigned long addr, struct Page *page){
    unsigned long *pte = lookup_pte((unsigned long)mm->pgd, addr, 0);
    if(pte && (*pte & (PEA_PRESENT | PTE_ADDRESS)) == (page->PhyAddr | PEA_PRESENT)){
        *pte = 0;
        invalidate(mm, addr);
        page_put(page);
    }
}

/* Private copies, including private file COW pages, have no backing
 * object reference. Stop concurrent user stores before writing the slot. */
static int evict_private(struct LocalMemManager *mm, unsigned long addr, unsigned long *pte){
    struct Page *page = pte_page(*pte);
    if(page->backing) return 0;
    if(*pte & PEA_ACCESSED){
        __atomic_fetch_and(pte, ~PEA_ACCESSED, __ATOMIC_RELAXED);
        invalidate(mm, addr);
        return 0;
    }
    unsigned long slot = swap_reserve();
    if(!slot) return 0;
    unsigned long old = *pte;
    *pte = (slot << PAGE_4K_SHIFT) | PEA_SWAPPED;
    invalidate(mm, addr);
    if(swap_io(slot, page, 1)){
        *pte = old;
        invalidate(mm, addr);
        swap_put(slot);
        PAGER_OBSERVED("private write rollback");
        return 0;
    }
    PAGER_OBSERVED("private swapout");
    int freed = __atomic_load_n(&page->RefCount, __ATOMIC_RELAXED) == 1;
    page_put(page);
    return freed;
}

static unsigned int scan_private(struct LocalMemManager *mm, unsigned long *table, int shift,
                                 unsigned long start, unsigned long end, unsigned int target){
    unsigned int freed = 0;
    unsigned long span = 1UL << shift;
    for(unsigned long addr = start; addr < end && freed < target && swap_available(); ){
        unsigned long *entry = &table[(addr >> shift) & 511];
        unsigned long limit = min(end, (addr & ~(span - 1)) + span);
        if((*entry & PEA_PRESENT) && !(*entry & PEA_PAGE_SIZE)){
            if(shift == PAGE_4K_SHIFT){
                freed += evict_private(mm, addr, entry);
                mm->clock_addr = limit;
            }else{
                freed += scan_private(mm, PHY_TO_VIRT(*entry & PTE_ADDRESS), shift - 9,
                                      addr, limit, target - freed);
            }
        }
        addr = limit;
    }
    return freed;
}

enum { 
    reclaim_batch = 32, 
    reclaim_watermark = 1024, 
    fault_reserve = 32 
};

/* Keep room to reload the instruction/stack that must report ENOMEM.
 * Kernel copies consume ordinary memory. Hardware faults can still reload
 * the user instruction or materialize errno/stack before control returns. */
struct Page *vm_new_data_page(int allow_reserve){
    if(!allow_reserve && buddy_free_normal_pages() < fault_reserve) 
        return NULL;

    return alloc_page(ZONE_NORMAL_INDEX, 1, PATTR(PG_VM_DATA));
}

static int live_vm_page(struct Page *page){
    return page && (page->Attribute & PATTR(PG_VM_DATA)) &&
           page->allocation_order == 0 && __atomic_load_n(&page->RefCount, __ATOMIC_RELAXED);
}

void page_get(struct Page *page){
    if(!live_vm_page(page)) return;
    __atomic_fetch_add(&page->ZoneStruct->TotalPagesLink, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&page->RefCount, 1, __ATOMIC_RELAXED);
}

void page_put(struct Page *page){
    if(!live_vm_page(page)) return;
    __atomic_fetch_sub(&page->ZoneStruct->TotalPagesLink, 1, __ATOMIC_RELAXED);
    if(__atomic_fetch_sub(&page->RefCount, 1, __ATOMIC_ACQ_REL) == 1)
        buddy_release_vm_page(page);
}

static unsigned int reclaim(unsigned int target){
    unsigned int freed = vm_reclaim_cache(target);
    
    if(freed >= target || !swap_available() || ListIsEmpty(&address_spaces)) 
        return freed;
    /* Two revolutions give young pages one second chance. Rotate the first
     * address space after each batch; skip entire absent page-table trees. */
    for(int pass = 0; pass < 2 && freed < target && swap_available(); pass++){
        struct List *last = address_spaces.prev;
        for(;;){
            struct List *node = address_spaces.next;
            struct LocalMemManager *mm = ContainerOf(node, struct LocalMemManager, reclaim_link);
            ListDelete(node);
            ListForeAdd(node, &address_spaces);

            unsigned long *root = PHY_TO_VIRT(mm->pgd);
            unsigned long start = mm->clock_addr;
            freed += scan_private(mm, root, PAGE_GDT_SHIFT, start, USER_LIMIT, target - freed);
            freed += scan_private(mm, root, PAGE_GDT_SHIFT, 0, start, target - freed);
            if(node == last || freed >= target || !swap_available()) 
                break;
        }
    }
    return freed;
}

/* Called with the VM lock, before resolving a user page. */
static void vm_balance_locked(void){
    static unsigned long wm_retry = reclaim_watermark;
    unsigned long free = buddy_free_normal_pages();

    if(free >= reclaim_watermark){
        // there is no need to reclaim
        wm_retry = reclaim_watermark;
        return;
    }

    if(free >= wm_retry) 
        return;

    unsigned int freed = reclaim(reclaim_batch);
    unsigned long remaining = buddy_free_normal_pages();
    /* If almost everything is active and swap is full, do not evict
     * the same instruction pages on every syscall or every refault. */
    wm_retry = freed == reclaim_batch ? reclaim_watermark :
               (remaining > reclaim_batch ? remaining - reclaim_batch : 0);
}

/* Walk existing subtrees only. An untouched, terabyte-sized reservation
 * costs no page-table allocations or per-page work during fork or unmap. */
static int walk_resident(struct LocalMemManager *mm, unsigned long *table, int shift,
                         unsigned long start, unsigned long end, struct LocalMemManager *child){
    unsigned long span = 1UL << shift;
    for(unsigned long addr = start; addr < end; ){
        unsigned long limit = min(end, (addr & ~(span - 1)) + span);
        unsigned long *entry = &table[(addr >> shift) & 511];
        if(*entry & PEA_PRESENT){
            if(shift > PAGE_4K_SHIFT){
                if(*entry & PEA_PAGE_SIZE) return -EINVAL;
                unsigned long *next = PHY_TO_VIRT(*entry & PTE_ADDRESS);
                int rc = walk_resident(mm, next, shift - 9, addr, limit, child);
                if(rc) return rc;
                if(!child){
                    int i = 0;
                    while(i < 512 && !next[i]) i++;
                    if(i == 512){
                        *entry = 0;
                        invalidate(mm, addr);
                        kfree(next);
                    }
                }
            }else if(child){
                vm_area_struct *vma = vma_find(mm, addr);
                if(!vma || addr < vma->start) return -EFAULT;
                unsigned long flags = *entry & ~PTE_ADDRESS;

                if((vma->mmap_flags & MAP_PRIVATE) && (flags & PEA_READ_WRITE))
                    flags = (flags & ~PEA_READ_WRITE) | PEA_COW;
                    
                struct Page *page = pte_page(*entry);
                int rc = map_page_4k((unsigned long)child->pgd, addr, page, flags);
                if(rc) return rc;
                page_get(page);
                if(flags & PEA_COW){
                    *entry = page->PhyAddr | flags;
                    invalidate(mm, addr);
                }
            }else{
                struct Page *page = pte_page(*entry);
                *entry = 0;
                invalidate(mm, addr);
                page_put(page);
            }
        }
        /* A non-present swap PTE also owns a reference. Fork can share
         * the immutable disk copy until either process faults it back in. */
        if(shift == PAGE_4K_SHIFT && (*entry & PEA_SWAPPED)){
            unsigned long slot = *entry >> PAGE_4K_SHIFT;
            if(child){
                unsigned long *dst = lookup_pte((unsigned long)child->pgd, addr, 1);
                if(!dst) return -ENOMEM;
                swap_get(slot);
                PAGER_OBSERVED("fork swap slot");
                *dst = *entry;
            }else{
                *entry = 0;
                swap_put(slot);
            }
        }
        addr = limit;
    }
    return 0;
}

void vm_unmap_pages(struct LocalMemManager *mm, unsigned long start, unsigned long end){
    walk_resident(mm, PHY_TO_VIRT(mm->pgd), PAGE_GDT_SHIFT, start, end, NULL);
}

static struct LocalMemManager *alloc_mm(const struct LocalMemManager *source){
    struct LocalMemManager *mm = kmalloc(sizeof(*mm), 0);
    if(!mm) return NULL;
    unsigned long *root = kmalloc(PAGE_4K_SIZE, 0);
    if(!root){ kfree(mm); return NULL; }
    memset(mm, 0, sizeof(*mm));
    if(source){
        mm->StartCode = source->StartCode;
        mm->EndCode = source->EndCode;
        mm->StartData = source->StartData;
        mm->EndData = source->EndData;
        mm->StartRoData = source->StartRoData;
        mm->EndRoData = source->EndRoData;
        mm->StartBrk = source->StartBrk;
        mm->EndBrk = source->EndBrk;
        mm->start_bss = source->start_bss;
        mm->end_bss = source->end_bss;
        mm->StartStack = source->StartStack;
    }
    vma_init(mm);
    if(source) mm->mmap_base = source->mmap_base;
    mm->clock_addr = 0;
    ListForeAdd(&mm->reclaim_link, &address_spaces);
    mm->users = 1;
    mm->pgd = (pml4t_t *)VIRT_TO_PHY(root);
    memset(root, 0, PAGE_4K_SIZE / 2);
    unsigned long *master = PHY_TO_VIRT(kernel_mm.pgd);
    for(int i = 256; i < 512; i++) root[i] = master[i] & ~PEA_IS_USER;
    return mm;
}

struct LocalMemManager *mm_create(void){
    vm_lock();
    struct LocalMemManager *mm = alloc_mm(NULL);
    vm_unlock();
    return mm;
}

int mm_create_flat_image(struct file *image, unsigned long base,
                         unsigned long stack_top, unsigned long heap_start,
                         struct LocalMemManager **result){
    if(!image || !result || stack_top <= base || heap_start < stack_top ||
       heap_start >= USER_LIMIT || ((stack_top | heap_start) & (PAGE_4K_SIZE - 1)) ||
       !vma_valid_range(base, stack_top - base)) return -EINVAL;

    unsigned long size = image->dentry->dir_node->file_size;
    if(!size || size > stack_top - base - PAGE_4K_SIZE) return -ENOEXEC;

    struct LocalMemManager *mm = mm_create();
    if(!mm) return -ENOMEM;
    unsigned long end = base + PAGE_4K_ALIGN_UP(size);
    /* The flat image combines instructions and initialized data. The rest
     * of its historical window supplies demand-zero BSS and the user stack. */
    long rc = vm_map(mm, image, base, size, PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_FIXED | MAP_PRIVATE, 0);
    if(rc >= 0)
        rc = vm_map(mm, NULL, end, stack_top - end, PROT_READ | PROT_WRITE,
                    MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, 0);
    if(rc < 0){
        mm_put(mm);
        return (int)rc;
    }

    mm->StartCode = base;
    mm->EndCode = base + size;
    mm->StartStack = stack_top;
    mm->StartBrk = mm->EndBrk = heap_start;
    *result = mm;
    return 0;
}

struct LocalMemManager *mm_fork(struct LocalMemManager *src){
    vm_lock();
    struct LocalMemManager *dst = alloc_mm(src);
    int rc = dst ? vma_clone_all(src, dst) : -ENOMEM;
    if(!rc)
        rc = walk_resident(src, PHY_TO_VIRT(src->pgd), PAGE_GDT_SHIFT, 0, USER_LIMIT, dst);
    vm_unlock();
    if(rc){ mm_put(dst); return NULL; }
    return dst;
}

unsigned long mm_root(const struct LocalMemManager *mm){
    return (unsigned long)mm->pgd;
}

void mm_get(struct LocalMemManager *mm){
    if(mm && mm != &kernel_mm)
        __atomic_fetch_add(&mm->users, 1, __ATOMIC_RELAXED);
}

void mm_put(struct LocalMemManager *mm){
    if(!mm || mm == &kernel_mm) return;
    if(__atomic_sub_fetch(&mm->users, 1, __ATOMIC_ACQ_REL)) return;
    vm_lock();
    ListDelete(&mm->reclaim_link);
    vm_unmap_pages(mm, 0, USER_LIMIT);
    vma_destroy_all(mm);
    kfree(PHY_TO_VIRT(mm->pgd));
    kfree(mm);
    vm_unlock();
}

/* On success the PTE owns a reference to its frame. The backing object,
 * when present, holds a separate reference even after all PTEs disappear. */
static int cow_write(struct LocalMemManager *mm, unsigned long addr, unsigned long *pte, int fault){
    struct Page *old = pte_page(*pte);
    struct Page *page = old;
    if(__atomic_load_n(&old->RefCount, __ATOMIC_ACQUIRE) > 1){
        page = vm_new_data_page(fault);
        if(!page) return -ENOMEM;
        memcopy(PHY_TO_VIRT(old->PhyAddr), PHY_TO_VIRT(page->PhyAddr), PAGE_4K_SIZE);
#ifdef TALIOS_EXPERIMENT
        vma_find(mm, addr)->cow_allocations++;
#endif
    }
    *pte = page->PhyAddr | (*pte & ~(PTE_ADDRESS | PEA_COW)) | PEA_READ_WRITE;
    invalidate(mm, addr);
    if(page != old) page_put(old);
    return 0;
}

static int resolve(struct LocalMemManager *mm, unsigned long addr, unsigned long access, int fault){
    vm_area_struct *vma = vma_find(mm, addr);
    /* x86 user pages that can be written or executed are also readable. */
    unsigned long allowed = access == PROT_READ ? PROT_READ | PROT_WRITE | PROT_EXEC : access;
    if(!vma || addr < vma->start || !(vma->prot & allowed)) return -EFAULT;
    
    int write = access == PROT_WRITE;

    unsigned long *pte = lookup_pte((unsigned long)mm->pgd, addr, 1);
    if(!pte) return -ENOMEM;

    unsigned long flags = PEA_PRESENT | PEA_IS_USER;
    if(!(vma->prot & PROT_EXEC)) flags |= nx_flag;

    struct Page *page;


    // this page is in memory
    if(*pte & PEA_PRESENT){
        if(!write || (*pte & PEA_READ_WRITE)) 
            return 0;

        if(*pte & PEA_COW) 
            return cow_write(mm, addr, pte, fault);

        if(!(vma->mmap_flags & MAP_SHARED)) 
            return -EACCES;
    }

    if(*pte & PEA_SWAPPED){
        // this page is in disk swap
        unsigned long slot = *pte >> PAGE_4K_SHIFT;
        page = vm_new_data_page(1);
        
        if(!page) 
            return -ENOMEM;
        
        int rc = swap_io(slot, page, 0);
        if(rc){ 
            page_put(page); 
            return rc; 
        }

        swap_put(slot);
        PAGER_OBSERVED("private swapin");
        
        if(vma->prot & PROT_WRITE) 
            flags |= PEA_READ_WRITE;

    }else if(vma->object){
        // here may be non name shared map named private/share map 
        int rc = vm_object_get_page(vma, addr, write, fault, &page);
        if(rc) 
            return rc;

        if((vma->mmap_flags & MAP_PRIVATE) && (vma->prot & PROT_WRITE)){
            flags |= PEA_COW;
        }else if(write){
            flags |= PEA_READ_WRITE;
        }
    }else{
        page = vm_new_data_page(fault);
        if(!page) 
            return -ENOMEM;
        
        memset(PHY_TO_VIRT(page->PhyAddr), 0, PAGE_4K_SIZE);
        if(vma->prot & PROT_WRITE) 
            flags |= PEA_READ_WRITE;
    }

    struct Page *previous = (*pte & PEA_PRESENT) ? pte_page(*pte) : NULL;
    *pte = page->PhyAddr | flags;
    
    invalidate(mm, addr);
    
    if(previous) page_put(previous);
    
    if(write && (flags & PEA_COW)) 
        return cow_write(mm, addr, pte, fault);

    return 0;
}

/* Returns with the VM lock held, including the error path. Keep it held
 * until the caller has finished dereferencing the user virtual address. */
static int lock_resident(struct LocalMemManager *mm, unsigned long addr, unsigned long access, int fault){
    unsigned long page = PAGE_4K_ALIGN_DOWN(addr);
    vm_lock();
    vm_balance_locked();
    int rc = resolve(mm, page, access, fault);
    if(rc == -ENOMEM){
        reclaim(reclaim_batch);
        rc = resolve(mm, page, access, fault);
    }
    return rc;
}

int vm_handle_page_fault(struct LocalMemManager *mm, unsigned long addr, unsigned long error){
    if(addr >= USER_LIMIT || !mm || !mm->pgd || (error & PF_RESERVED) ||
       ((error & PF_PRESENT) && !(error & PF_WRITE))) return -EFAULT;
    unsigned long access = (error & PF_WRITE) ? PROT_WRITE :
                           (error & PF_FETCH) ? PROT_EXEC : PROT_READ;
    int rc = lock_resident(mm, addr, access, 1);
    vm_unlock();
    return rc;
}

int vm_copy_user(void *user, void *kernel, unsigned long len, int write){
    if(!verify_area(user, len)) return -EFAULT;
    struct LocalMemManager *mm = CURRENT->lmm;
    unsigned long addr = (unsigned long)user;
    while(len){
        unsigned long part = min(len, PAGE_4K_SIZE - (addr & (PAGE_4K_SIZE - 1)));
        int rc = lock_resident(mm, addr, write ? PROT_WRITE : PROT_READ, 0);
        if(!rc){
            if(write) memcopy(kernel, (void *)addr, part);
            else memcopy((void *)addr, kernel, part);
        }
        vm_unlock();
        if(rc) return rc;
        kernel = (char *)kernel + part;
        addr += part;
        len -= part;
    }
    return 0;
}

long strnlen_user(const char *src, unsigned long size){
    struct LocalMemManager *mm = CURRENT->lmm;
    unsigned long total = 0;
    while(total < size){
        const char *p = src + total;
        unsigned long part = min(size - total, PAGE_4K_SIZE - ((unsigned long)p & (PAGE_4K_SIZE - 1)));
        if(!verify_area((void *)p, part)) return -1;
        int rc = lock_resident(mm, (unsigned long)p, PROT_READ, 0);
        unsigned long n = 0;
        if(!rc) while(n < part && p[n]) n++;
        vm_unlock();
        if(rc) return -1;
        total += n;
        if(n < part) break;
    }
    return total;
}

#ifdef TALIOS_EXPERIMENT
/* Inspect only populated page-table subtrees. The experiment's RSS is the
 * number of resident 4 KiB data pages in one private anonymous mapping. */
long vm_test_revoke_write(struct LocalMemManager *mm, unsigned long addr){
    vm_lock();
    vm_area_struct *vma = vma_find(mm, addr);
    int rc = -EINVAL;
    if(vma && addr >= vma->start && (vma->mmap_flags & MAP_SHARED) &&
       (vma->mmap_flags & MAP_ANONYMOUS) && (vma->prot & PROT_WRITE)){
        struct Page *page;
        rc = vm_object_get_page(vma, addr, 0, 0, &page);
        if(!rc){
            vm_writeprotect(mm, addr, page);
            page_put(page);
        }
    }
    vm_unlock();
    return rc;
}

static long count_experiment_pages(unsigned long *table, int shift, unsigned long start,
                                   unsigned long end, int shared_only){
    unsigned long span = 1UL << shift;
    long count = 0;
    for(unsigned long addr = start; addr < end; ){
        unsigned long entry = table[(addr >> shift) & 511];
        unsigned long next = min(end, (addr & ~(span - 1)) + span);
        if(entry & PEA_PRESENT){
            if(shift == PAGE_4K_SHIFT)
                count += !shared_only || __atomic_load_n(&pte_page(entry)->RefCount, __ATOMIC_RELAXED) > 1;
            else{
                if(entry & PEA_PAGE_SIZE) return -EINVAL;
                long sub = count_experiment_pages(PHY_TO_VIRT(entry & PTE_ADDRESS),
                                                   shift - 9, addr, next, shared_only);
                if(sub < 0) return sub;
                count += sub;
            }
        }
        addr = next;
    }
    return count;
}

long sys_exp_memory(unsigned long metric, unsigned long start, unsigned long length){
    struct LocalMemManager *mm = CURRENT->lmm;
    vm_lock();
    vm_area_struct *v = vma_find(mm, start);
    long result = -EINVAL;
    if(v && start == v->start && length == v->end - v->start &&
       (v->mmap_flags & (MAP_ANONYMOUS | MAP_PRIVATE)) == (MAP_ANONYMOUS | MAP_PRIVATE)){
        if(metric == COW_ALLOCATIONS) result = v->cow_allocations;
        if(metric == RESIDENT_PAGES || metric == SHARED_FRAMES)
            result = count_experiment_pages(PHY_TO_VIRT(mm->pgd), PAGE_GDT_SHIFT,
                                            start, v->end, metric == SHARED_FRAMES);
    }
    vm_unlock();
    return result;
}
#endif

