#include "memory.h"
#include "memory_internal.h"
#include "printk.h"
#include "lib.h"
#include "task.h"

struct GlobalMemManager MMS;

extern char _text;
extern char _etext;
extern char _edata;
extern char _end;
extern char _erodata;

static unsigned long dma_zone_index;
static unsigned long normal_zone_index;
static unsigned long unmapped_zone_index;


enum { 
    page_batch = 8, 
    local_limit = 512 
};

struct page_pool {
    SpinLock_T lock;
    unsigned int count;
    struct Page *pages[local_limit];
} __attribute__((aligned(64)));

static struct page_pool local_pages[NR_CPUS];

static void reserve_phys_range(unsigned long start, unsigned long end,
                               unsigned long attr){
    unsigned long first = PAGE_4K_INDEX(PAGE_4K_ALIGN_DOWN(start));
    unsigned long last  = PAGE_4K_INDEX(PAGE_4K_ALIGN_UP(end));

    if(last > MMS.PagesCount) last = MMS.PagesCount;
    for(unsigned long pfn = first; pfn < last; pfn++){
        struct Page *page = MMS.PagesGroup + pfn;
        if(page->ZoneStruct != NULL && !page->reserved){
            page->reserved = 1;
            page->ZoneStruct->PageFreeCount--;
            page->ZoneStruct->PageUsingCount++;
            page->Attribute |= attr;
            if(page->RefCount == 0){
                page->RefCount = 1;
                page->ZoneStruct->TotalPagesLink++;
            }
        }
    }
}

static unsigned long *table_from_entry(unsigned long entry){
    return PHY_TO_VIRT(entry & PAGE_4K_MASK);
}

static struct Zone *allocation_zone(int selector){
    unsigned long index;
    switch(selector){
        case ZONE_NORMAL_INDEX: index = normal_zone_index; break;
        case ZONE_DMA_INDEX: index = dma_zone_index; break;
        case ZONE_UNMAPED_INDEX: index = unmapped_zone_index; break;
        default: return NULL;
    }
    if(index >= MMS.ZonesCount) return NULL;
    return &MMS.ZonesGroup[index];
}

/* Callers validate the request before rounding up to a buddy block. */
static unsigned int allocation_order(unsigned int count){
    unsigned int order = 0;
    
    while((1U << order) < count) 
        order++;
    
    return order;
}

unsigned long buddy_free_normal_pages(void){
    struct Zone *zone = allocation_zone(ZONE_NORMAL_INDEX);
    return zone ? __atomic_load_n(&zone->PageFreeCount, __ATOMIC_RELAXED) : 0;
}



/* Buddy owns the per-order free lists. Moving idle pages between a zone and a
 * per-CPU pool does not allocate them or change the zone's free-page count. */
static void link_free_block(struct Zone *zone, struct Page *head, int order){
    head->free_order = order;
    ListBackAdd(&zone->free_area[order].free_list, &head->buddy_list);
    zone->free_area[order].nr_free++;
}

static void unlink_free_block(struct Zone *zone, struct Page *head, int order){
    ListDelete(&head->buddy_list);
    head->free_order = -1;
    zone->free_area[order].nr_free--;
}

static struct Page *buddy_take_locked(struct Zone *zone, unsigned int order){
    unsigned int available = order;
    while(available < MAX_ORDER && !zone->free_area[available].nr_free)
        available++;
    if(available == MAX_ORDER) return NULL;

    struct Page *head = ContainerOf(zone->free_area[available].free_list.next,
                                    struct Page, buddy_list);
    unlink_free_block(zone, head, available);
    while(available > order){
        available--;
        link_free_block(zone, head + (1UL << available), available);
    }
    return head;
}

static struct Page *buddy_take(struct Zone *zone, unsigned int order){
    unsigned long irq = spin_lock_irqsave(&zone->lock);
    struct Page *page = buddy_take_locked(zone, order);
    spin_unlock_irqrestore(&zone->lock, irq);
    return page;
}

/* Caller holds the zone lock, or is constructing the boot-time lists. */
static void buddy_return_locked(struct Page *page, unsigned int order){
    struct Zone *zone = page->ZoneStruct;
    unsigned long index = PAGE_4K_INDEX(page->PhyAddr);
    while(order < MAX_ORDER - 1){
        unsigned long buddy = index ^ (1UL << order);
        if(buddy < PAGE_4K_INDEX(zone->ZoneStartAddr) ||
           buddy >= PAGE_4K_INDEX(zone->ZoneEndAddr) || MMS.PagesGroup[buddy].free_order != (int)order)
            break;
        unlink_free_block(zone, &MMS.PagesGroup[buddy], order);
        index = min(index, buddy);
        order++;
    }
    link_free_block(zone, &MMS.PagesGroup[index], order);
}

/* Normal-zone order-0 pages only. Nested locks always go pool -> zone. */
static struct Page *pcp_take(struct Zone *zone){
    unsigned long irq = irq_save();

    struct page_pool *pool = &local_pages[CURRENT->cpu_id];
    raw_spin_lock(&pool->lock);
    
    if(!pool->count){
        raw_spin_lock(&zone->lock);
        while(pool->count < page_batch){
            struct Page *page = buddy_take_locked(zone, 0);
            if(!page) break;
            pool->pages[pool->count++] = page;
        }
        raw_spin_unlock(&zone->lock);
    }
    struct Page *page = pool->count ? pool->pages[--pool->count] : NULL;

    raw_spin_unlock(&pool->lock);
    irq_restore(irq);
    return page;
}

static int pcp_return(struct Page *page){
    unsigned long irq = irq_save();
    struct page_pool *pool = &local_pages[CURRENT->cpu_id];

    raw_spin_lock(&pool->lock);

    int cached = pool->count < local_limit;

    if(cached)
        pool->pages[pool->count++] = page;

    raw_spin_unlock(&pool->lock);
    irq_restore(irq);

    return cached;
}

static void drain_local_pages(struct Zone *zone){
    for(int cpu = 0; cpu < NR_CPUS; cpu++){
        struct page_pool *pool = &local_pages[cpu];
        unsigned long irq = spin_lock_irqsave(&pool->lock);

        if(pool->count){
            raw_spin_lock(&zone->lock);

            while(pool->count)
                buddy_return_locked(pool->pages[--pool->count], 0);

            raw_spin_unlock(&zone->lock);
        }

        spin_unlock_irqrestore(&pool->lock, irq);
    }
}

struct Page *alloc_page(int selector, int count, unsigned long attrs){
    struct Zone *zone = allocation_zone(selector);
    
    if(!zone || count <= 0 || count > (1 << (MAX_ORDER - 1))) 
        return NULL;
    
    int normal = selector == ZONE_NORMAL_INDEX;
    
    if((attrs & PATTR(PG_VM_DATA)) && (!normal || count != 1)) 
        return NULL;

    unsigned int order = allocation_order(count);

    struct Page *page = normal && !order ? pcp_take(zone) : buddy_take(zone, order);
    
    if(!page && normal){
        drain_local_pages(zone);
        page = buddy_take(zone, order);
    }

    if(!page) 
        return NULL;

    unsigned int pages = 1U << order;

    if(selector != ZONE_UNMAPED_INDEX) 
        attrs |= PATTR(PG_PTABLE_MAPPED);
    
    for(unsigned int i = 0; i < pages; i++)
        page[i].Attribute = attrs;
    
    /* Ownership is established by alloc_page() and ends at release. */
    page->allocation_order = order;
    page->RefCount = 1;    /* An allocation has a single owner, including high orders. */
    
    __atomic_fetch_sub(&zone->PageFreeCount, pages, __ATOMIC_RELAXED);
    __atomic_fetch_add(&zone->PageUsingCount, pages, __ATOMIC_RELAXED);
    __atomic_fetch_add(&zone->TotalPagesLink, 1, __ATOMIC_RELAXED);
    
    return page;
}

unsigned long page_phys_addr(const struct Page *page){
    return page->PhyAddr;
}

/* count is expressed in contiguous 2 MiB blocks. */
struct Page *alloc_page_big(int selector, int count, unsigned long attrs){
    const int pages_per_block = PAGE_2M_SIZE / PAGE_4K_SIZE;
    if(count <= 0 || count > (1 << (MAX_ORDER - 1)) / pages_per_block) return NULL;
    return alloc_page(selector, count * pages_per_block, attrs);
}

/* The caller owns the last reference and has already dropped it to zero. */
static void release_block(struct Page *page, unsigned int order){
    struct Zone *zone = page->ZoneStruct;
    unsigned int pages = 1U << order;

    for(unsigned int i = 0; i < pages; i++)
        page[i].Attribute = 0;

    page->allocation_order = -1;
    page->backing = 0;

    __atomic_fetch_add(&zone->PageFreeCount, pages, __ATOMIC_RELAXED);
    __atomic_fetch_sub(&zone->PageUsingCount, pages, __ATOMIC_RELAXED);

    if(!order && zone == allocation_zone(ZONE_NORMAL_INDEX) && pcp_return(page))
        return;

    unsigned long irq = spin_lock_irqsave(&zone->lock);
    buddy_return_locked(page, order);
    spin_unlock_irqrestore(&zone->lock, irq);
}

int free_page(struct Page *page, int count){
    if(!page || !page->ZoneStruct || count <= 0 || count > (1 << (MAX_ORDER - 1)))
        return 0;

    unsigned int order = allocation_order(count);

    if(page->reserved || page->slab || page->allocation_order != (int)order ||
       (page->Attribute & PATTR(PG_VM_DATA))) 
        return 0;

    unsigned long expected = 1;
    if(!__atomic_compare_exchange_n(&page->RefCount, &expected, 0, 0,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) 
        return 0;

    __atomic_fetch_sub(&page->ZoneStruct->TotalPagesLink, 1, __ATOMIC_RELAXED);

    release_block(page, order);
    return 1;
}

void buddy_release_vm_page(struct Page *page){
    /* page_put handed the allocator this exclusive, unreferenced VM frame. */
    if(!page || page->allocation_order != 0 || !(page->Attribute & PATTR(PG_VM_DATA)) ||
       __atomic_load_n(&page->RefCount, __ATOMIC_ACQUIRE) != 0) 
       return;

    release_block(page, 0);
}

/* Partition each contiguous run into the largest blocks aligned to their
 * physical page numbers. Reserved frames split runs within the same zone. */
static void buddy_build_free_lists(void){
    for(unsigned long i = 0; i < MMS.ZonesCount; i++){
        struct Zone *zone = &MMS.ZonesGroup[i];
        for(unsigned int order = 0; order < MAX_ORDER; order++)
            ListInit(&zone->free_area[order].free_list);

        unsigned long cursor = 0;
        while(cursor < zone->PagesCount){
            if(zone->PagesGroup[cursor].reserved){
                cursor++;
                continue;
            }
            unsigned long end = cursor + 1;
            while(end < zone->PagesCount && !zone->PagesGroup[end].reserved)
                end++;

            while(cursor < end){
                struct Page *head = &zone->PagesGroup[cursor];
                unsigned long pfn = PAGE_4K_INDEX(head->PhyAddr);
                unsigned int order = MAX_ORDER - 1;
                while((1UL << order) > end - cursor || (pfn & ((1UL << order) - 1)))
                    order--;
                link_free_block(zone, head, order);
                cursor += 1UL << order;
            }
        }
    }
}

static void init_direct_map(void);

void buddy_init(void){

    MMS = (struct GlobalMemManager){0};

    MMS.StartCode   = (unsigned long)(&_text);
    MMS.EndCode     = (unsigned long)(&_etext);
    MMS.EndData     = (unsigned long)(&_edata);
    MMS.EndRoData   = (unsigned long)(&_erodata);
    MMS.StartBrk      = (unsigned long)(&_end);
    

    ColorPrintfk(BLUE, BLACK, "TYPE(1. Normal RAM, 2. ROM OR Reserved, 3. ACPI Reclaimable Memory,\
        4. ACPI NVS memory, 5. Area containing bad memory)\n");
    struct E820 *p = (struct E820*)(MEM_STRUCT_ADDR);

    unsigned long TotalMemory   = 0;
    unsigned long StartAddr     = 0;
    unsigned long EndAddr       = 0;

    for(int i = 0; i < MAX_GMD_LEN; i++){

        ColorPrintfk(YELLOW, BLACK, "ADDR : %X, Length : %X, Type : %x \n", \
        p->address, p->length, p->type);

        if(p->type == 1) TotalMemory += p->length;

        MMS.descriptor[i].address = p->address;
        MMS.descriptor[i].length  = p->length;
        MMS.descriptor[i].type    = p->type;
        MMS.GMDLength++;

        p++;

        if(p->type > 4 || p->type < 1 || p->length == 0) break;

    }
    ColorPrintfk(BLUE, BLACK, "Memory OS Could Use Is %D B Totally\n", TotalMemory);
    unsigned long TotalPage = 0;

    // Count Total Page
    for(unsigned int i = 0; i < MMS.GMDLength; i++){

        if(MMS.descriptor[i].type != 1) continue;

        struct E820 *CurrentMD  =  MMS.descriptor + i; 

        StartAddr   = PAGE_4K_ALIGN_UP(CurrentMD->address);
        EndAddr     = PAGE_4K_ALIGN_DOWN((CurrentMD->address + CurrentMD->length));
        if(EndAddr  <= StartAddr) continue;
        TotalPage += (EndAddr - StartAddr) >> PAGE_4K_SHIFT;
    }
    ColorPrintfk(BLUE, BLACK, "Page Num OS Have Is %D Totally\n", TotalPage);

    // Include Memory Gap And ROM
    TotalMemory = 0;
    for(unsigned int i = 0; i < MMS.GMDLength; i++)
        if(MMS.descriptor[i].type == 1){
            unsigned long end = MMS.descriptor[i].address + MMS.descriptor[i].length;
            if(end > TotalMemory) TotalMemory = end;
        }
                    
    // Init PageGroup
    // our pages struct is stored in an continuous area

    MMS.PagesGroup  = (struct Page*)MEM_GAP_ALIGN(MMS.StartBrk);
    MMS.PagesCount   = TotalMemory >> PAGE_4K_SHIFT;
    MMS.PagesLength = (TotalMemory >> PAGE_4K_SHIFT) * sizeof(struct Page);
    memset(MMS.PagesGroup, 0x00, MMS.PagesLength);

    // Init ZoneGroup

    MMS.ZonesGroup  = (struct Zone*)MEM_GAP_ALIGN((unsigned long)MMS.PagesGroup + MMS.PagesLength);
    MMS.ZonesCount   = 0; // Assume Here
    MMS.ZonesLength = MMS.GMDLength * sizeof(struct Zone);
    memset(MMS.ZonesGroup, 0x00, MMS.ZonesLength);

    for(unsigned int i = 0; i < MMS.GMDLength; i++){
        if(MMS.descriptor[i].type != 1)
        continue;

        StartAddr   = PAGE_4K_ALIGN_UP(MMS.descriptor[i].address);
        EndAddr     = PAGE_4K_ALIGN_DOWN(MMS.descriptor[i].address + MMS.descriptor[i].length);

        if(StartAddr >= EndAddr)
        continue;


        struct Zone * z = MMS.ZonesGroup + MMS.ZonesCount;

        z -> GMM           = &MMS;

        z -> Attribute     = 0;

        z -> PagesGroup    = MMS.PagesGroup + (StartAddr >> PAGE_4K_SHIFT);
        z -> PageFreeCount = (EndAddr - StartAddr) >> PAGE_4K_SHIFT;
        z -> PagesCount    = z -> PageFreeCount;
        z -> PageUsingCount= 0;
        z -> TotalPagesLink= 0;
        spin_lock_init(&z->lock);

        z -> ZoneEndAddr   = EndAddr;
        z -> ZoneStartAddr = StartAddr;
        z -> ZoneLength    = EndAddr - StartAddr;

        MMS.ZonesCount++;

        for(unsigned long CurrentAddr = StartAddr; CurrentAddr < EndAddr; CurrentAddr += PAGE_4K_SIZE){
            struct Page * p = MMS.PagesGroup + (CurrentAddr >> PAGE_4K_SHIFT);

            // Init PagesGroup
            p->slab = NULL;
            p->backing = 0;
            p->free_order = -1;
            p -> Attribute     = 0;
            p -> PhyAddr       = CurrentAddr;
            p -> RefCount      = 0;
            p -> ZoneStruct    = z;
            p -> reserved      = 0;
            p->allocation_order = -1;
            ListInit(&p->buddy_list);
        }
    }
    // !!!!!!!!!!!!!!!!!!!!!

    MMS.ZonesLength = MMS.ZonesCount * sizeof(struct Zone);

    ColorPrintfk(BLUE, BLACK, "PageGroup pagegroup in : %p, pagegroup size : %D s, pagegroup length : %D B\n",
                                                    MMS.PagesGroup, MMS.PagesCount, MMS.PagesLength);

    ColorPrintfk(BLUE, BLACK, "ZoneGroup zonegroup in : %p, zonegroup size : %D s, zonegroup length : %D B\n",
                                                    MMS.ZonesGroup, MMS.ZonesCount, MMS.ZonesLength);
    
    // Marked Zone Which Is the Unmapped

    // curiosity
    dma_zone_index    = 0;
    normal_zone_index = 1;
    unmapped_zone_index = MMS.ZonesCount;

    for(unsigned long i = 0; i < MMS.ZonesCount; i++){
        struct Zone * z = MMS.ZonesGroup + i;
        // 4GB For Kernel In Zone Normal
        if(z->ZoneStartAddr >= (1UL << 32)){
            unmapped_zone_index = i;
            break;
        }
    }

    MMS.EndStruct = (unsigned long)MEM_GAP_ALIGN((MMS.ZonesGroup + MMS.ZonesCount));

    // Init Page Attribute Used In Kernel Init

    reserve_phys_range(0, VIRT_TO_PHY(MMS.EndStruct),
                       PATTR(PG_KERNEL) | PATTR(PG_KERNEL_INIT) |
                       PATTR(PG_PTABLE_MAPPED));


    init_direct_map();
    buddy_build_free_lists();
}

/* head.S maps the first GiB. New direct-map tables must be writable before
 * the rest of RAM can enter Buddy or supply a slab. */
static unsigned long *boot_table(unsigned long *next_pfn){
    unsigned long limit = min(MMS.PagesCount, PAGE_4K_INDEX(PAGE_1G_SIZE));
    while(*next_pfn < limit){
        struct Page *page = &MMS.PagesGroup[(*next_pfn)++];
        if(!page->ZoneStruct || page->reserved) continue;
        unsigned long phys = page->PhyAddr;
        reserve_phys_range(phys, phys + PAGE_4K_SIZE,
                           PATTR(PG_PTABLE_MAPPED) | PATTR(PG_KERNEL_INIT) | PATTR(PG_KERNEL));
        unsigned long *table = PHY_TO_VIRT(phys);
        memset(table, 0, PAGE_4K_SIZE);
        return table;
    }
    ColorPrintfk(RED, BLACK, "Cannot allocate bootstrap direct-map page table\n");
    for(;;) hlt();
}

static void init_direct_map(void){
    unsigned long next_pfn = PAGE_4K_INDEX(PAGE_4K_ALIGN_UP(VIRT_TO_PHY(MMS.EndStruct)));
    unsigned long Cr3 = GetCr3();
    unsigned long *pml4 = PHY_TO_VIRT(Cr3 & PAGE_4K_MASK);

    for(unsigned long zi = 0; zi < MMS.ZonesCount; zi++){
        struct Zone *zone = MMS.ZonesGroup + zi;
        /* Map the complete enclosing huge-page range.  A usable E820 range
         * may start or end in the middle of a 2 MiB block, while the direct
         * map is still needed for every allocatable 4 KiB page in it. */
        unsigned long start = PAGE_2M_ALIGN_DOWN(zone->ZoneStartAddr);
        unsigned long end = PAGE_2M_ALIGN_UP(zone->ZoneEndAddr);

        for(unsigned long physical = start; physical < end;
            physical += PAGE_2M_SIZE){
            unsigned long vaddr = PAGE_OFFSET + physical;
            unsigned long *entry = pml4 + GetBits(vaddr, PAGE_GDT_SHIFT, 9);

            if(!*entry){
                unsigned long *page = boot_table(&next_pfn);
                *entry = VIRT_TO_PHY(page) | PEA_SUPERVISOR_TABLE;
            }
            if(*entry & PEA_PAGE_SIZE) continue;

            unsigned long *pdpt = table_from_entry(*entry);
            entry = pdpt + GetBits(vaddr, PAGE_1G_SHIFT, 9);
            if(!*entry){
                unsigned long *page = boot_table(&next_pfn);
                *entry = VIRT_TO_PHY(page) | PEA_SUPERVISOR_TABLE;
            }
            if(*entry & PEA_PAGE_SIZE) continue;

            unsigned long *pd = table_from_entry(*entry);
            entry = pd + GetBits(vaddr, PAGE_2M_SHIFT, 9);
            *entry = physical | PEA_SUPERVISOR_ENTRY;
        }
    }

    FlushTLB();
}

