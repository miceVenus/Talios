#include "mmap.h"
#include "task.h"
#include "errno.h"
#include "cpu.h"
#include "smp.h"
#include "semaphore.h"
#include "swap.h"
#ifdef TALIOS_EXPERIMENT
#include "../checks/exp_memory.h"
#endif

#define PTE_ADDRESS 0x000ffffffffff000UL
#define PF_PRESENT  1UL
#define PF_WRITE    2UL
#define PF_RESERVED 8UL
#define PF_FETCH   16UL

extern struct GlobalMemManager MMS;
extern struct LocalMemManager InitLmm;
/* Assign a stable shard at mm creation, independent of task migration.
 * The layout lock pins VMA membership. Cross-mm edits take only affected
 * shards in ascending order, never upgrade a lock held by a fault. */
static semaphore_t mm_shards[NR_CPUS], layout_lock;
static unsigned int next_shard;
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
    for(int i = 0; i < NR_CPUS; i++) semaphore_init(&mm_shards[i], 1);
    semaphore_init(&layout_lock, 1);
    ListInit(&address_spaces);
    vm_cache_init();
}

void vm_lock(struct LocalMemManager *mm){ semaphore_acquire(&mm_shards[mm->vm_shard]); }
void vm_unlock(struct LocalMemManager *mm){ semaphore_release(&mm_shards[mm->vm_shard]); }
void vm_layout_lock(void){ semaphore_acquire(&layout_lock); }
void vm_layout_unlock(void){ semaphore_release(&layout_lock); }

void vm_lock_mask(unsigned long mask){
    while(mask){
        int i = __builtin_ctzl(mask);
        semaphore_acquire(&mm_shards[i]);
        mask &= mask - 1;
    }
}
void vm_unlock_mask(unsigned long mask){
    while(mask){
        int i = __builtin_ctzl(mask);
        semaphore_release(&mm_shards[i]);
        mask &= mask - 1;
    }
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

int MapPage4K(unsigned long pgd, unsigned long addr, struct Page *page, unsigned long flags){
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
       !(*pte & PEA_ACCESSED)) return 0;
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

enum { reclaim_batch = 32, low_pages = 1024, fault_reserve = 32 };

/* Keep room to reload the instruction/stack that must report ENOMEM.
 * Kernel copies consume ordinary memory. Hardware faults can still reload
 * the user instruction or materialize errno/stack before control returns. */
struct Page *vm_new_data_page(int fault){
    if(!fault && normal_page_supply() < fault_reserve) return NULL;
    return AllocPage4K(ZONE_NORMAL_INDEX, 1, 0);
}
static unsigned int reclaim(unsigned int target){
    unsigned int freed = vm_reclaim_cache(target);
    if(freed >= target || !swap_available() || ListIsEmpty(&address_spaces)) return freed;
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
            vm_lock(mm);
            unsigned long start = mm->clock_addr;
            freed += scan_private(mm, root, PAGE_GDT_SHIFT, start, USER_LIMIT, target - freed);
            freed += scan_private(mm, root, PAGE_GDT_SHIFT, 0, start, target - freed);
            vm_unlock(mm);
            if(node == last || freed >= target || !swap_available()) break;
        }
    }
    return freed;
}

static void vm_balance(void){
    static int reclaiming;
    static unsigned long retry_at = low_pages;
    unsigned long free = normal_page_supply();
    if(free >= low_pages){
        if(__atomic_load_n(&retry_at, __ATOMIC_RELAXED) != low_pages)
            __atomic_store_n(&retry_at, low_pages, __ATOMIC_RELAXED);
        return;
    }
    if(free >= __atomic_load_n(&retry_at, __ATOMIC_RELAXED) ||
       __atomic_exchange_n(&reclaiming, 1, __ATOMIC_ACQUIRE)) return;
    vm_layout_lock();
    if(normal_page_supply() < low_pages){
        unsigned int freed = reclaim(reclaim_batch);
        unsigned long remaining = normal_page_supply();
        /* If almost everything is active and swap is full, do not evict
         * the same instruction pages on every syscall or every refault. */
        unsigned long retry = freed == reclaim_batch ? low_pages :
                              (remaining > reclaim_batch ? remaining - reclaim_batch : 0);
        __atomic_store_n(&retry_at, retry, __ATOMIC_RELAXED);
    }
    vm_layout_unlock();
    __atomic_store_n(&reclaiming, 0, __ATOMIC_RELEASE);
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
                vm_area_struct *vma = find_vma(mm, addr);
                if(!vma || addr < vma->start) return -EFAULT;
                unsigned long flags = *entry & ~PTE_ADDRESS;

                if((vma->mmap_flags & MAP_PRIVATE) && (flags & PEA_READ_WRITE))
                    flags = (flags & ~PEA_READ_WRITE) | PEA_COW;
                    
                struct Page *page = pte_page(*entry);
                int rc = MapPage4K((unsigned long)child->pgd, addr, page, flags);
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
    lmm_init(mm);
    if(source) mm->mmap_base = source->mmap_base;
    mm->clock_addr = 0;
    mm->vm_shard = next_shard++ % NR_CPUS;
    ListForeAdd(&mm->reclaim_link, &address_spaces);
    mm->users = 1;
    mm->pgd = (pml4t_t *)VIRT_TO_PHY(root);
    memset(root, 0, PAGE_4K_SIZE / 2);
    unsigned long *master = PHY_TO_VIRT(InitLmm.pgd);
    for(int i = 256; i < 512; i++) root[i] = master[i] & ~PEA_IS_USER;
    return mm;
}

struct LocalMemManager *mm_create(void){
    vm_layout_lock();
    struct LocalMemManager *mm = alloc_mm(NULL);
    vm_layout_unlock();
    return mm;
}

struct LocalMemManager *mm_fork(struct LocalMemManager *src){
    vm_layout_lock();
    vm_lock(src);
    struct LocalMemManager *dst = alloc_mm(src);
    int rc = dst ? vma_clone_all(src, dst) : -ENOMEM;
    if(!rc)
        rc = walk_resident(src, PHY_TO_VIRT(src->pgd), PAGE_GDT_SHIFT, 0, USER_LIMIT, dst);
    vm_unlock(src);
    vm_layout_unlock();
    if(rc){ mm_put(dst); return NULL; }
    return dst;
}

void mm_put(struct LocalMemManager *mm){
    if(!mm || mm == &InitLmm) return;
    if(__atomic_sub_fetch(&mm->users, 1, __ATOMIC_ACQ_REL)) return;
    unsigned long mask = vm_lock_range(mm, 0, USER_LIMIT);
    ListDelete(&mm->reclaim_link);
    vm_unmap_pages(mm, 0, USER_LIMIT);
    vma_destroy_all(mm);
    kfree(PHY_TO_VIRT(mm->pgd));
    kfree(mm);
    vm_unlock_range(mask);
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
        find_vma(mm, addr)->cow_allocations++;
#endif
    }
    *pte = page->PhyAddr | (*pte & ~(PTE_ADDRESS | PEA_COW)) | PEA_READ_WRITE;
    invalidate(mm, addr);
    if(page != old) page_put(old);
    return 0;
}

static int resolve(struct LocalMemManager *mm, unsigned long addr, unsigned long access, int fault){
    vm_area_struct *vma = find_vma(mm, addr);
    /* x86 user pages that can be written or executed are also readable. */
    unsigned long allowed = access == PROT_READ ? PROT_READ | PROT_WRITE | PROT_EXEC : access;
    if(!vma || addr < vma->start || !(vma->prot & allowed)) return -EFAULT;
    
    int write = access == PROT_WRITE;

    unsigned long *pte = lookup_pte((unsigned long)mm->pgd, addr, 1);
    if(!pte) return -ENOMEM;
    unsigned long flags = PEA_PRESENT | PEA_IS_USER;
    if(!(vma->prot & PROT_EXEC)) flags |= nx_flag;
    struct Page *page;
    if(*pte & PEA_PRESENT){
        if(!write || (*pte & PEA_READ_WRITE)) return 0;
        if(*pte & PEA_COW) return cow_write(mm, addr, pte, fault);
        if(!(vma->mmap_flags & MAP_SHARED)) return -EACCES;
    }

    if(*pte & PEA_SWAPPED){
        unsigned long slot = *pte >> PAGE_4K_SHIFT;
        page = AllocPage4K(ZONE_NORMAL_INDEX, 1, 0);
        if(!page) return -ENOMEM;
        int rc = swap_io(slot, page, 0);
        if(rc){ page_put(page); return rc; }
        swap_put(slot);
        PAGER_OBSERVED("private swapin");
        if(vma->prot & PROT_WRITE) flags |= PEA_READ_WRITE;
    }else if(vma->object){
        int rc = vm_backing_page(vma, addr, write, fault, &page);
        if(rc) return rc;
        if((vma->mmap_flags & MAP_PRIVATE) && (vma->prot & PROT_WRITE)){
            flags |= PEA_COW;
        }else if(write){
            flags |= PEA_READ_WRITE;
        }
    }else{
        page = vm_new_data_page(fault);
        if(!page) return -ENOMEM;
        memset(PHY_TO_VIRT(page->PhyAddr), 0, PAGE_4K_SIZE);
        if(vma->prot & PROT_WRITE) flags |= PEA_READ_WRITE;
    }

    if(*pte & PEA_PRESENT) page_put(pte_page(*pte));
    *pte = page->PhyAddr | flags;
    invalidate(mm, addr);
    if(write && (flags & PEA_COW)) return cow_write(mm, addr, pte, fault);
    return 0;
}

/* Returns with this mm locked, including the error path. Keep it locked
 * until the caller has finished dereferencing the user virtual address. */
static int lock_resident(struct LocalMemManager *mm, unsigned long addr, unsigned long access, int fault){
    unsigned long page = PAGE_4K_ALIGN_DOWN(addr);
    vm_balance();
    vm_lock(mm);
    int rc = resolve(mm, page, access, fault);
    if(rc == -ENOMEM){
        vm_unlock(mm);
        vm_layout_lock();
        reclaim(reclaim_batch);
        vm_layout_unlock();
        vm_lock(mm);
        rc = resolve(mm, page, access, fault);
    }
    return rc;
}

int handle_page_fault(struct LocalMemManager *mm, unsigned long addr, unsigned long error){
    if(addr >= USER_LIMIT || !mm || !mm->pgd || (error & PF_RESERVED) ||
       ((error & PF_PRESENT) && !(error & PF_WRITE))) return -EFAULT;
    unsigned long access = (error & PF_WRITE) ? PROT_WRITE :
                           (error & PF_FETCH) ? PROT_EXEC : PROT_READ;
    int rc = lock_resident(mm, addr, access, 1);
    vm_unlock(mm);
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
        vm_unlock(mm);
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
        vm_unlock(mm);
        if(rc) return -1;
        total += n;
        if(n < part) break;
    }
    return total;
}

#ifdef TALIOS_EXPERIMENT
/* Inspect only populated page-table subtrees. The experiment's RSS is the
 * number of resident 4 KiB data pages in one private anonymous mapping. */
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
    vm_lock(mm);
    vm_area_struct *v = find_vma(mm, start);
    long result = -EINVAL;
    if(v && start == v->start && length == v->end - v->start &&
       (v->mmap_flags & (MAP_ANONYMOUS | MAP_PRIVATE)) == (MAP_ANONYMOUS | MAP_PRIVATE)){
        if(metric == COW_ALLOCATIONS) result = v->cow_allocations;
        if(metric == RESIDENT_PAGES || metric == SHARED_FRAMES)
            result = count_experiment_pages(PHY_TO_VIRT(mm->pgd), PAGE_GDT_SHIFT,
                                            start, v->end, metric == SHARED_FRAMES);
    }
    vm_unlock(mm);
    return result;
}
#endif

