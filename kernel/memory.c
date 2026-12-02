#include "memory.h"
#include "printk.h"
#include "lib.h"
#include "task.h"
#include "errno.h"
#include "vma.h"
#include "mmap.h"
#include "utils/bitmap.h"

struct GlobalMemManager MMS;

extern char _text;
extern char _etext;
extern char _edata;
extern char _end;
extern char _erodata;

unsigned long ZoneDmaIndex;
unsigned long ZoneNormalIndex;
unsigned long ZoneUnmapedIndex;

static void reserve_phys_range(unsigned long start, unsigned long end,
                               unsigned long attr);

static struct SlabCache KmallocSlabSet[KMALLOC_SLAB_SIZE];

struct Slab* CreatSlab(unsigned long size, int ZoneSelector){
    if(!size || size > PAGE_2M_SIZE) return NULL;
    struct Slab* slab = (struct Slab*)kmalloc(sizeof(struct Slab), 0);

    if(!slab) return NULL;

    memset(slab, 0, sizeof(struct Slab));

    ListInit(&(slab->list));
    slab->ColorCount = slab->FreeCount = PAGE_2M_SIZE / size;
    slab->ColorLength   = bitmap_word_count(slab->FreeCount);
    slab->ColorMap      = (unsigned long*)kmalloc(sizeof(unsigned long) * slab->ColorLength, 0);

    if(!(slab->ColorMap)) {kfree(slab); return NULL;}

    memset(slab->ColorMap, 0, sizeof(unsigned long) * slab->ColorLength);

    slab->page          = AllocPage(ZoneSelector, 1, PATTR(PG_KERNEL));

    if(!(slab->page)) {kfree(slab -> ColorMap); kfree(slab); return NULL;}

    slab->Vaddress      = PHY_TO_VIRT(slab->page->PhyAddr);

    return slab;
}

struct SlabCache* CreateSlabCache(  unsigned long SlabSize, void *(*Constructor)(void *Vaddr, unsigned long arg), 
                                    void *(*Destructor)(void *Vaddr, unsigned long arg), unsigned long arg){
    if(!SlabSize || SlabSize > PAGE_2M_SIZE) return NULL;
    struct SlabCache *SC= (struct SlabCache *)kmalloc(sizeof(struct SlabCache), 0);
    if(SC == NULL)  return NULL;

    memset(SC, 0, sizeof(struct SlabCache));

    unsigned long size = ALIGN_WITH_LONG(SlabSize);

    SC -> Constructor   =   Constructor;
    SC -> Destructor    =   Destructor;
    SC -> TotalUse      =   0;

    SC -> CachePool     =   CreatSlab(size, ZONE_NORMAL_INDEX);
    if(!(SC -> CachePool)) {kfree(SC); return NULL;}

    SC -> TotalFree     +=  SC->CachePool->FreeCount;
    SC -> size          =   size;

    SC -> CacheDmaPool  = NULL;

    return SC;
}

int DeleteSlabCache(struct SlabCache *SC){
    if(SC->TotalUse) return 0;
    struct Slab *head = SC->CachePool;
    while(!ListIsEmpty(&head->list)){
        struct Slab *slab = ContainerOf(head->list.next, struct Slab, list);
        ListDelete(&slab->list);
        kfree(slab->ColorMap);
        FreePage(slab->page, 1);
        kfree(slab);
    }
    kfree(head->ColorMap);
    FreePage(head->page, 1);
    kfree(head);
    kfree(SC);
    return 1;
}

static void *take_slab_slot(struct SlabCache *cache){
    struct Slab *slab = cache->CachePool;
    do{
        if(slab->FreeCount){
            unsigned long index = bitmap_first_clear(slab->ColorMap, slab->ColorCount);
            if(index < slab->ColorCount){
                bitmap_set(slab->ColorMap, index);
                slab->FreeCount--;
                slab->UsingCount++;
                cache->TotalFree--;
                cache->TotalUse++;
                return (char *)slab->Vaddress + index * cache->size;
            }
        }
        slab = ContainerOf(slab->list.next, struct Slab, list);
    }while(slab != cache->CachePool);
    return NULL;
}

static long slab_slot(struct SlabCache *cache, struct Slab *slab, void *ptr){
    unsigned long offset = (unsigned long)ptr - (unsigned long)slab->Vaddress;
    if(offset >= PAGE_2M_SIZE || offset % cache->size) return -1;
    unsigned long i = offset / cache->size;
    if(i >= slab->ColorCount || !bitmap_test(slab->ColorMap, i)) return -1;
    return i;
}

static void release_slab_slot(struct SlabCache *cache, struct Slab *slab, unsigned long i){
    bitmap_clear(slab->ColorMap, i);
    slab->FreeCount++;
    slab->UsingCount--;
    cache->TotalFree++;
    cache->TotalUse--;
}

void *AllocSlab(struct SlabCache *cache, unsigned long arg){
    unsigned long irq = spin_lock_irqsave(&cache->lock);
    if(!cache->TotalFree){
        struct Slab *slab = CreatSlab(cache->size, ZONE_NORMAL_INDEX);
        if(slab){
            ListBackAdd(&cache->CachePool->list, &slab->list);
            cache->TotalFree += slab->FreeCount;
        }
    }
    void *ptr = take_slab_slot(cache);
    spin_unlock_irqrestore(&cache->lock, irq);
    return ptr && cache->Constructor ? cache->Constructor(ptr, arg) : ptr;
}

int FreeSlab(struct SlabCache *cache, void *ptr, unsigned long arg){
    unsigned long irq = spin_lock_irqsave(&cache->lock);
    struct Slab *slab = cache->CachePool;
    do{
        long index = slab_slot(cache, slab, ptr);
        if(index >= 0){
            /* The caller's live slot pins this slab while its destructor runs. */
            if(cache->Destructor){
                spin_unlock_irqrestore(&cache->lock, irq);
                cache->Destructor(ptr, arg);
                irq = spin_lock_irqsave(&cache->lock);
            }
            release_slab_slot(cache, slab, index);
            int empty = slab != cache->CachePool && !slab->UsingCount &&
                        cache->TotalFree >= slab->ColorCount * 3 / 2;
            if(empty){
                cache->TotalFree -= slab->ColorCount;
                ListDelete(&slab->list);
            }
            spin_unlock_irqrestore(&cache->lock, irq);
            if(empty){
                kfree(slab->ColorMap);
                FreePage(slab->page, 1);
                kfree(slab);
            }
            return 1;
        }
        slab = ContainerOf(slab->list.next, struct Slab, list);
    }while(slab != cache->CachePool);
    spin_unlock_irqrestore(&cache->lock, irq);
    return 0;
}

unsigned long SlabCacheInit(){
    unsigned long TempAddr = VIRT_TO_PHY(MMS.EndStruct);
    unsigned long StartAddr = MEM_GAP_ALIGN(MMS.EndStruct);
    
    for(int i = 0; i < KMALLOC_SLAB_SIZE; i++){
        KmallocSlabSet[i].size = 32UL << i;
        struct Slab *CachePool  = (struct Slab*)StartAddr;
        CachePool->ColorCount   = PAGE_2M_SIZE / KmallocSlabSet[i].size;
        CachePool->UsingCount   = 0;
        CachePool->FreeCount    = CachePool->ColorCount;
        ListInit(&CachePool->list);
        CachePool->ColorLength  = bitmap_word_count(CachePool->ColorCount);
        CachePool->ColorMap     = (unsigned long*)(StartAddr + sizeof(struct Slab));
        memset(CachePool->ColorMap, 0, CachePool->ColorLength * sizeof(unsigned long));

        MMS.EndStruct = (unsigned long)CachePool->ColorMap + (CachePool->ColorLength * sizeof(unsigned long));
        StartAddr = MEM_GAP_ALIGN(MMS.EndStruct);

        KmallocSlabSet[i].CachePool = CachePool;
        KmallocSlabSet[i].TotalFree = CachePool->ColorCount;
    }

    // ColorPrintfk(   BLUE, BLACK, "MMS.BitsMap:%X, ZoneStruct->FreeCount:%X, ZoneStruct->UsingCount:%X \n", 
    //                 MMS.BitsMap[0], MMS.ZonesGroup->PageFreeCount, MMS.ZonesGroup->PageUsingCount);

    /* TempAddr is already a physical address. */
    reserve_phys_range(TempAddr, VIRT_TO_PHY(MMS.EndStruct),
                       PATTR(PG_KERNEL) | PATTR(PG_KERNEL_INIT) |
                       PATTR(PG_PTABLE_MAPPED));

    // ColorPrintfk(   BLUE, BLACK, "MMS.BitsMap:%X, ZoneStruct->FreeCount:%X, ZoneStruct->UsingCount:%X \n", 
    //                 MMS.BitsMap[0], MMS.ZonesGroup->PageFreeCount, MMS.ZonesGroup->PageUsingCount);

    for(int i = 0; i < KMALLOC_SLAB_SIZE; i++){
        unsigned long virtual   = PAGE_2M_ALIGN_UP(MMS.EndStruct + PAGE_2M_SIZE * i);
        unsigned long Physical  = VIRT_TO_PHY(virtual);
        struct Page *page = (struct Page*)(MMS.PagesGroup + PAGE_4K_INDEX(Physical));
        reserve_phys_range(Physical, Physical + PAGE_2M_SIZE,
                           PATTR(PG_PTABLE_MAPPED) | PATTR(PG_KERNEL_INIT) |
                           PATTR(PG_KERNEL));
        page->slab = KmallocSlabSet[i].CachePool;
        page->slab->owner = &KmallocSlabSet[i];
        KmallocSlabSet[i].CachePool->page = page;
        KmallocSlabSet[i].CachePool->Vaddress = (void *)virtual;
    }

    // ColorPrintfk(   BLUE, BLACK, "MMS.BitsMap:%X, ZoneStruct->FreeCount:%X, ZoneStruct->UsingCount:%X \n", 
    //                 MMS.BitsMap[0], MMS.ZonesGroup->PageFreeCount, MMS.ZonesGroup->PageUsingCount);
    
    return 1;
}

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

/* Caller holds the zone lock, or is constructing the boot-time lists. */
static struct Page *get_page_from_freelist(struct Zone *zone, unsigned int order, unsigned long flags){
    unsigned int available = order;
    
    while(available < MAX_ORDER && !zone->free_area[available].nr_free) 
        available++;
    
    if(available == MAX_ORDER) 
        return NULL;
    
    struct Page *head = ContainerOf(zone->free_area[available].free_list.next, struct Page, buddy_list);
    
    unlink_free_block(zone, head, available);
    
    while(available > order){
        available--;
        link_free_block(zone, head + (1UL << available), available);
    }

    unsigned long pages = 1UL << order;
    
    __atomic_fetch_sub(&zone->PageFreeCount, pages, __ATOMIC_RELAXED);
    
    zone->PageUsingCount += pages;
    
    __atomic_fetch_add(&zone->TotalPagesLink, pages, __ATOMIC_RELAXED);
    
    for(unsigned long i = 0; i < pages; i++){
        head[i].allocation_order = i ? -1 : (int)order;
        head[i].RefCount = 1;
        head[i].Attribute = flags;
    }

    return head;
}

static void __free_pages_core(struct Page *page, int order){
    struct Zone *zone = page->ZoneStruct;
    unsigned long index = PAGE_4K_INDEX(page->PhyAddr);
    while(order < MAX_ORDER - 1){
        unsigned long buddy = index ^ (1UL << order);
        if(buddy < PAGE_4K_INDEX(zone->ZoneStartAddr) ||
           buddy >= PAGE_4K_INDEX(zone->ZoneEndAddr) || MMS.PagesGroup[buddy].free_order != order)
            break;
        unlink_free_block(zone, &MMS.PagesGroup[buddy], order);
        index = min(index, buddy);
        order++;
    }
    link_free_block(zone, &MMS.PagesGroup[index], order);
}

void __free_pages(struct Page *page, int order){

    struct Zone *zone = page->ZoneStruct;

    __free_pages_core(page, order);

    __atomic_fetch_add(&zone->PageFreeCount, 1UL << order, __ATOMIC_RELAXED);
    zone->PageUsingCount -= (1 << order);
    __atomic_fetch_sub(&zone->TotalPagesLink, 1UL << order, __ATOMIC_RELAXED);

    for(int j = 0; j < (1 << order); j++){
        (page + j)->allocation_order = -1;
        (page + j)->RefCount--;
        (page + j)->Attribute = 0;
    }
}

unsigned long is_this_zone(unsigned long zone_index, int zone_selector){
    switch(zone_selector){
        // lower 16MiB
        case ZONE_DMA_INDEX:
            return zone_index == ZoneDmaIndex;

        // lower 4GiB
        case ZONE_NORMAL_INDEX:
            return zone_index == ZoneNormalIndex;

        // upper 4GiB
        case ZONE_UNMAPED_INDEX:
            return zone_index == ZoneUnmapedIndex;
    }

    return 0;
}

static unsigned int get_order(unsigned int number){
    unsigned int order = 0;

    while(order < MAX_ORDER){
        if(number <= (1 << order)) break;
        order++;
    }

    return order;
}

enum { 
    page_batch = 8, 
    local_limit = 16 
};

// per-cpu struct with max 16 pages in one cpu
struct page_pool {
    SpinLock_T lock;
    unsigned int count;
    struct Page *pages[local_limit];
} __attribute__((aligned(64)));

static struct page_pool local_pages[NR_CPUS];

static void drain_local_pages(void){
    for(int cpu = 0; cpu < NR_CPUS; cpu++){
        struct page_pool *pool = &local_pages[cpu];
        unsigned long flags = spin_lock_irqsave(&pool->lock);
        
        while(pool->count){
            struct Page *page = pool->pages[--pool->count];
            raw_spin_lock(&page->ZoneStruct->lock);
            __free_pages(page, 0);
            raw_spin_unlock(&page->ZoneStruct->lock);
        }

        spin_unlock_irqrestore(&pool->lock, flags);
    }
}

unsigned long normal_page_supply(void){
    struct Zone *zone = &MMS.ZonesGroup[ZoneNormalIndex];
    /* The reserve is measured in the buddy lists. Per-CPU pools retain
     * up to local_limit additional pages each, available before the slow path. */
    return __atomic_load_n(&zone->PageFreeCount, __ATOMIC_RELAXED);
}

static struct Page *alloc_buddy_pages(int zone_selector, unsigned int number, unsigned long PageAttr){
    unsigned long attr = PageAttr;
    if(zone_selector != ZONE_UNMAPED_INDEX) 
        attr |= PATTR(PG_PTABLE_MAPPED);

    unsigned int order = get_order(number);

    if(!number || order >= MAX_ORDER) 
        return NULL;

    for(int i = 0; i < MMS.ZonesCount; i++){
        struct Zone * zone = MMS.ZonesGroup + i;
        if(!is_this_zone(i, zone_selector)){
            continue;
        }

        unsigned long irq = spin_lock_irqsave(&zone->lock);
        
        struct Page *page = get_page_from_freelist(zone, order, attr);
        
        spin_unlock_irqrestore(&zone->lock, irq);

        if(page) 
            return page;
    }

    return NULL;
}

static struct Page *alloc_pages(int zone, unsigned int count, unsigned long flags){
    struct Page *page = alloc_buddy_pages(zone, count, flags);
    if(!page && zone == ZONE_NORMAL_INDEX){
        drain_local_pages();
        page = alloc_buddy_pages(zone, count, flags);
    }
    return page;
}

int free_pages(struct Page *page, int number){
    unsigned long order = get_order(number);

    if(!page || !page->ZoneStruct || number <= 0 || order >= MAX_ORDER) return 0;

    unsigned long irq = spin_lock_irqsave(&page->ZoneStruct->lock);
    if(page->reserved || page->RefCount != 1 ||
       page->allocation_order != (int)order){
        spin_unlock_irqrestore(&page->ZoneStruct->lock, irq);
        return 0;
    }
    __free_pages(page, order);
    spin_unlock_irqrestore(&page->ZoneStruct->lock, irq);

    return 1;
}

/* AllocPage keeps its historical meaning: number of contiguous 2 MiB blocks. */
struct Page *AllocPage(int ZoneSelector, int number, unsigned long PageAttr){
    if(number <= 0 || number > (1 << (MAX_ORDER - 1)) / 512) 
        return NULL;
    return alloc_pages(ZoneSelector, number * 512, PageAttr);
}

struct Page *AllocPage4K(int ZoneSelector, int number, unsigned long PageAttr){
    
    if(ZoneSelector != ZONE_NORMAL_INDEX || number != 1)
        return alloc_pages(ZoneSelector, number, PageAttr);
    
    unsigned long flags = irq_save();
    struct page_pool *pool = &local_pages[CURRENT->cpu_id];
    raw_spin_lock(&pool->lock);
    if(!pool->count){
        struct Zone *zone = &MMS.ZonesGroup[ZoneNormalIndex];
        raw_spin_lock(&zone->lock);
        for(int i = 0; i < page_batch; i++){
            struct Page *page = get_page_from_freelist(zone, 0, 0);
            if(!page) break;
            pool->pages[pool->count++] = page;
        }
        raw_spin_unlock(&zone->lock);
    }
    struct Page *page = pool->count ? pool->pages[--pool->count] : NULL;
    raw_spin_unlock(&pool->lock);
    irq_restore(flags);
    if(!page) return alloc_pages(ZoneSelector, 1, PageAttr);
    page->backing = 0;
    page->Attribute = PageAttr | PATTR(PG_PTABLE_MAPPED);
    return page;
}

int FreePage(struct Page *page, int number){
    if(number <= 0 || number > (1 << (MAX_ORDER - 1)) / 512) return 0;
    return free_pages(page, number * 512);
}

int FreePage4K(struct Page *page, int number){
    return free_pages(page, number);
}


/* Keep the descriptor and bitmap at the end of each expansion slab.
 * Growing a size class never recursively allocates from a second class. */
static int grow_class(struct SlabCache *cache){
    struct Page *page = AllocPage(ZONE_NORMAL_INDEX, 1, PATTR(PG_KERNEL));
    if(!page) return 0;
    char *base = (char *)PHY_TO_VIRT(page->PhyAddr);
    struct Slab *slab = (struct Slab *)(base + PAGE_2M_SIZE - sizeof(*slab));
    unsigned long words = bitmap_word_count(PAGE_2M_SIZE / cache->size);
    unsigned long *bitmap = (unsigned long *)slab - words;
    *slab = (struct Slab){.owner = cache, .page = page, .Vaddress = base,
                          .ColorMap = bitmap, .ColorLength = words};
    slab->FreeCount = slab->ColorCount = ((char *)bitmap - base) / cache->size;
    memset(bitmap, 0, words * sizeof(*bitmap));
    page->slab = slab;
    ListBackAdd(&cache->CachePool->list, &slab->list);
    cache->TotalFree += slab->FreeCount;
    return 1;
}

void *kmalloc(unsigned long size, unsigned long flags){
    (void)flags;
    for(int i = 0; i < KMALLOC_SLAB_SIZE; i++){
        struct SlabCache *cache = &KmallocSlabSet[i];
        if(cache->size < size) continue;
        unsigned long irq = spin_lock_irqsave(&cache->lock);
        void *ptr = NULL;
        if(cache->TotalFree || grow_class(cache)) ptr = take_slab_slot(cache);
        spin_unlock_irqrestore(&cache->lock, irq);
        return ptr;
    }
    return NULL;
}

unsigned int kfree(void *ptr){
    if(!ptr || (unsigned long)ptr < PAGE_OFFSET) return 0;
    unsigned long head = PAGE_4K_INDEX(PAGE_2M_ALIGN_DOWN(VIRT_TO_PHY(ptr)));
    if(head >= MMS.PagesCount) return 0;
    struct Slab *slab = MMS.PagesGroup[head].slab;
    if(!slab) return 0;
    struct SlabCache *cache = slab->owner;
    unsigned long flags = spin_lock_irqsave(&cache->lock);
    long index = slab_slot(cache, slab, ptr);
    if(index >= 0){
        release_slab_slot(cache, slab, index);
        if(slab != cache->CachePool && !slab->UsingCount){
            cache->TotalFree -= slab->FreeCount;
            ListDelete(&slab->list);
            slab->page->slab = NULL;
            FreePage(slab->page, 1);
        }
    }
    spin_unlock_irqrestore(&cache->lock, flags);
    return index >= 0;
}

static unsigned long *table_from_entry(unsigned long entry){
    return PHY_TO_VIRT(entry & PAGE_4K_MASK);
}

/* The allocator owns one reference initially. VM references may also be
 * held by a page-table entry or a resident backing object. */
void page_get(struct Page *page){
    __atomic_fetch_add(&page->ZoneStruct->TotalPagesLink, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&page->RefCount, 1, __ATOMIC_RELAXED);
}

void page_put(struct Page *page){
    if(__atomic_fetch_sub(&page->RefCount, 1, __ATOMIC_ACQ_REL) != 1){
        __atomic_fetch_sub(&page->ZoneStruct->TotalPagesLink, 1, __ATOMIC_RELAXED);
        return;
    }
    /* Transfer the final allocation reference to the local free pool. */
    page->RefCount = 1;
    unsigned long irq = irq_save();
    struct page_pool *pool = &local_pages[CURRENT->cpu_id];
    raw_spin_lock(&pool->lock);
    if(pool->count < local_limit && page->ZoneStruct == &MMS.ZonesGroup[ZoneNormalIndex]){
        pool->pages[pool->count++] = page;
    }else{
        raw_spin_lock(&page->ZoneStruct->lock);
        __free_pages(page, 0);
        raw_spin_unlock(&page->ZoneStruct->lock);
    }
    raw_spin_unlock(&pool->lock);
    irq_restore(irq);
}

void init_buddy_system(){
    
    for(unsigned int i = 0; i < MMS.ZonesCount; i++){

        struct Zone * z = MMS.ZonesGroup + i;

        for(int j = 0; j < MAX_ORDER; j++){
            z -> free_area[j].nr_free = 0;
            ListInit(&z -> free_area[j].free_list);
        }

        int bp = 0;
        while (bp < z->PagesCount){

            if((z->PagesGroup + bp)->reserved){
                bp++;
                continue;
            }
            
            unsigned long run_start = bp;

            while(bp < z->PagesCount && !(z->PagesGroup + bp)->reserved) {
                bp++;
            }

            unsigned long run_end = bp;

            unsigned long cursor = run_start;

            while(cursor < run_end){

                int order   = MAX_ORDER - 1;
                int remains = run_end - cursor;
                unsigned long abs_page_index = PAGE_4K_INDEX(z -> ZoneStartAddr) + cursor;
                
                while(order > 0){
                    unsigned long block_pages = 1UL << order;
                    if((1 << order) <= remains && ((abs_page_index & (block_pages - 1)) == 0)){
                        break;
                    }
                    order--;
                }

                __free_pages_core(z->PagesGroup + cursor, order);

                cursor += (1 << (order));

            }
        }
    }
}
void InitMemory(){

    MMS = (struct GlobalMemManager){
        .descriptor = {0},
        .GMDLength  =  0
    };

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
                    
    // Init BitsMap

    MMS.BitsMap = (unsigned long *)MEM_GAP_ALIGN(MMS.StartBrk);
    MMS.BitsMapCount = TotalMemory >> PAGE_4K_SHIFT;

    MMS.BitsMapLength = ((TotalMemory >> PAGE_4K_SHIFT) + 7) >> 3;

    memset(MMS.BitsMap, 0xff, MMS.BitsMapLength);

    // Init PageGroup
    // our pages struct is stored in an continuous area

    MMS.PagesGroup  = (struct Page*)MEM_GAP_ALIGN(((unsigned long)MMS.BitsMap + MMS.BitsMapLength));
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
            MMS.BitsMap[BITS_MAP_4KB_INDEX(CurrentAddr)] ^= BITS_MAP_4KB_BIT_PATTERN(CurrentAddr);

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

    ColorPrintfk(BLUE, BLACK, "BitsMap bitsmap in : %p, bitsmap size : %D b, bitsmap length : %D B\n", 
                                                    MMS.BitsMap, MMS.BitsMapCount, MMS.BitsMapLength);

    ColorPrintfk(BLUE, BLACK, "PageGroup pagegroup in : %p, pagegroup size : %D s, pagegroup length : %D B\n",
                                                    MMS.PagesGroup, MMS.PagesCount, MMS.PagesLength);

    ColorPrintfk(BLUE, BLACK, "ZoneGroup zonegroup in : %p, zonegroup size : %D s, zonegroup length : %D B\n",
                                                    MMS.ZonesGroup, MMS.ZonesCount, MMS.ZonesLength);
    
    // Marked Zone Which Is the Unmapped

    // curiosity
    ZoneDmaIndex    = 0;
    ZoneNormalIndex = 1;
    ZoneUnmapedIndex= 0;

    for(unsigned long i = 0; i < MMS.ZonesCount; i++){
        struct Zone * z = MMS.ZonesGroup + i;
        // 4GB For Kernel In Zone Normal
        if(z -> ZoneStartAddr == 0x100000000 && !ZoneUnmapedIndex){
            ZoneUnmapedIndex = i;
        }
    }

    MMS.EndStruct = (unsigned long)MEM_GAP_ALIGN((MMS.ZonesGroup + MMS.ZonesCount));

    // Init Page Attribute Used In Kernel Init

    reserve_phys_range(0, VIRT_TO_PHY(MMS.EndStruct),
                       PATTR(PG_KERNEL) | PATTR(PG_KERNEL_INIT) |
                       PATTR(PG_PTABLE_MAPPED));


    SlabCacheInit();
    
    init_buddy_system();

    // Flush The Consistency Mapping 

    // unsigned long CR3 = GetCr3();
 
    // ColorPrintfk(BLUE, BLACK, "CR3 : %X ; PML4E : %X ; PDPTE : %X ; \n", CR3, *PHY_TO_VIRT(CR3), \
    //                                                                     *PHY_TO_VIRT(*(PHY_TO_VIRT(CR3)) & (~0xff)));
    // *PHY_TO_VIRT(CR3 & (~0xfffUL)) = 0;

    // FlushTLB();
}

void InitPageTable(){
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
                void *page = kmalloc(PAGE_4K_SIZE, 0);
                if(!page) continue;
                memset(page, 0, PAGE_4K_SIZE);
                *entry = VIRT_TO_PHY(page) | PEA_SUPERVISOR_TABLE;
            }
            if(*entry & PEA_PAGE_SIZE) continue;

            unsigned long *pdpt = table_from_entry(*entry);
            entry = pdpt + GetBits(vaddr, PAGE_1G_SHIFT, 9);
            if(!*entry){
                void *page = kmalloc(PAGE_4K_SIZE, 0);
                if(!page) continue;
                memset(page, 0, PAGE_4K_SIZE);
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

unsigned long GetPageAttr(struct Page* p){
    if(p == NULL){
        ColorPrintfk(RED, BLACK, "p is NULL In GetPageAttr()\n");
        return 0;
    }else{
        return p->Attribute;
    }
}

unsigned long SetPageAttr(struct Page* p, unsigned long flags){
    if(p == NULL){
        ColorPrintfk(RED, BLACK, "p is NULL In SetPageAttr()\n");
        return 0;
    }else{
        p->Attribute = flags;
        return 1;
    }
}
