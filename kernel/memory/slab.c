#include "slab.h"
#include "memory.h"
#include "memory_types.h"
#include "utils/bitmap.h"

#define KMALLOC_CACHE_COUNT 16
#define INLINE_OBJECT_LIMIT (PAGE_4K_SIZE / 4)
static struct SlabCache kmalloc_caches[KMALLOC_CACHE_COUNT];

static unsigned int order_for_bytes(unsigned long bytes){
    unsigned int order = 0;
    while((PAGE_4K_SIZE << order) < bytes)
        order++;
    return order;
}

static void configure_cache(struct SlabCache *cache, unsigned long size){
    cache->object_size = ALIGN_WITH_LONG(size);
    cache->min_order = order_for_bytes(cache->object_size);
    /* Aim for four objects without growing past 16 KiB just to batch them. */
    unsigned long target = min(4 * cache->object_size, 4 * PAGE_4K_SIZE);
    cache->preferred_order = max(cache->min_order, order_for_bytes(target));
}

void slab_init(void){
    for(int i = 0; i < KMALLOC_CACHE_COUNT; i++){
        configure_cache(&kmalloc_caches[i], 32UL << i);
        kmalloc_caches[i].is_kmalloc = 1;
    }
}

static void set_slab_owner(struct Page *head, unsigned int order, struct Slab *slab){
    for(unsigned long i = 0; i < (1UL << order); i++)
        head[i].slab = slab;
}

/* Small caches bootstrap themselves with metadata at the end of the page.
 * For large slots, keeping metadata off-block preserves full-page objects
 * and their natural alignment. Their descriptors fit in a small kmalloc cache. */
static struct Slab *slab_create(struct SlabCache *cache){
    unsigned int order = cache->preferred_order;
    struct Page *page = alloc_page(ZONE_NORMAL_INDEX, 1U << order, PATTR(PG_KERNEL));

    if(!page && order != cache->min_order){
        order = cache->min_order;
        page = alloc_page(ZONE_NORMAL_INDEX, 1U << order, PATTR(PG_KERNEL));
    }

    if(!page) return NULL;

    char *base = (char *)PHY_TO_VIRT(page->PhyAddr);
    unsigned long bytes = PAGE_4K_SIZE << order;
    unsigned long slots = bytes / cache->object_size;
    unsigned long words = bitmap_word_count(slots);
    unsigned long bitmap_bytes = words * sizeof(unsigned long);
    struct Slab *slab;
    unsigned long *bitmap;

    if(cache->object_size <= INLINE_OBJECT_LIMIT){
        slab = (struct Slab *)(base + bytes - sizeof(*slab));
        bitmap = (unsigned long *)slab - words;
        slots = ((char *)bitmap - base) / cache->object_size;
    }else{
        slab = kmalloc(sizeof(*slab) + bitmap_bytes, 0);
        if(!slab){
            free_page(page, 1U << order);
            return NULL;
        }
        bitmap = (unsigned long *)(slab + 1);
    }

    *slab = (struct Slab){.owner = cache, .page = page, .base = base,
                          .slot_bitmap = bitmap,
                          .slot_count = slots, .free_slots = slots, .order = order};

    memset(bitmap, 0, bitmap_bytes);
    ListInit(&slab->list);
    set_slab_owner(page, order, slab);
    return slab;
}

static void attach_slab(struct SlabCache *cache, struct Slab *slab){
    if(cache->first_slab)
        ListBackAdd(&cache->first_slab->list, &slab->list);
    else
        cache->first_slab = slab;
    cache->total_free += slab->free_slots;
}

/* The cache lock protects detachment. A rejected block stays in the cache. */
static int discard_empty_slab(struct SlabCache *cache, struct Slab *slab){
    if(cache->first_slab == slab){
        cache->first_slab = ListIsEmpty(&slab->list) ? NULL :
                            ContainerOf(slab->list.next, struct Slab, list);
    }
    ListDelete(&slab->list);
    cache->total_free -= slab->free_slots;

    struct Page *page = slab->page;
    unsigned int order = slab->order;
    set_slab_owner(page, order, NULL);
    if(!free_page(page, 1U << order)){
        set_slab_owner(page, order, slab);
        attach_slab(cache, slab);
        return 0;
    }
    if(cache->object_size > INLINE_OBJECT_LIMIT)
        kfree(slab);
    return 1;
}

struct SlabCache *slab_cache_create(unsigned long object_size,
                                    void *(*constructor)(void *object, unsigned long arg),
                                    void *(*destructor)(void *object, unsigned long arg),
                                    unsigned long arg){
    (void)arg;
    if(!object_size || object_size > PAGE_2M_SIZE) return NULL;

    struct SlabCache *cache = kmalloc(sizeof(*cache), 0);
    if(!cache) return NULL;
    *cache = (struct SlabCache){.constructor = constructor, .destructor = destructor};
    configure_cache(cache, object_size);

    struct Slab *first = slab_create(cache);
    if(!first){
        kfree(cache);
        return NULL;
    }
    attach_slab(cache, first);
    return cache;
}

int slab_cache_destroy(struct SlabCache *cache){
    if(!cache || cache->is_kmalloc) return 0;
    unsigned long flags = spin_lock_irqsave(&cache->lock);
    while(!cache->total_in_use && cache->first_slab){
        if(!discard_empty_slab(cache, cache->first_slab))
            break;
    }
    int empty = cache->first_slab == NULL;
    spin_unlock_irqrestore(&cache->lock, flags);
    if(empty) kfree(cache);
    return empty;
}

static void *get_slab_slot(struct SlabCache *cache){
    struct Slab *slab = cache->first_slab;
    do{
        if(slab->free_slots){
            unsigned long slot = bitmap_find_first_free(slab->slot_bitmap, slab->slot_count);
            if(slot < slab->slot_count){
                bitmap_set(slab->slot_bitmap, slot);
                slab->free_slots--;
                cache->total_free--;
                cache->total_in_use++;
                return (char *)slab->base + slot * cache->object_size;
            }
        }
        slab = ContainerOf(slab->list.next, struct Slab, list);
    }while(slab != cache->first_slab);
    return NULL;
}

static struct Slab *object_slab(void *object){
    if((unsigned long)object < PAGE_OFFSET) return NULL;
    unsigned long pfn = PAGE_4K_INDEX(VIRT_TO_PHY(object));
    return pfn < MMS.PagesCount ? MMS.PagesGroup[pfn].slab : NULL;
}

static int release_slot(struct SlabCache *cache, void *object, unsigned long arg,
                        int constructed){
    unsigned long flags = spin_lock_irqsave(&cache->lock);
    struct Slab *slab = object_slab(object);
    if(!slab || slab->owner != cache){
        spin_unlock_irqrestore(&cache->lock, flags);
        return 0;
    }
    unsigned long offset = (unsigned long)object - (unsigned long)slab->base;
    unsigned long slot = offset / cache->object_size;
    if(offset % cache->object_size || slot >= slab->slot_count ||
       !bitmap_test(slab->slot_bitmap, slot)){
        spin_unlock_irqrestore(&cache->lock, flags);
        return 0;
    }

    if(constructed && cache->destructor){
        /* The caller's live slot pins the slab while the callback runs. */
        spin_unlock_irqrestore(&cache->lock, flags);
        cache->destructor(object, arg);
        flags = spin_lock_irqsave(&cache->lock);
    }
    bitmap_clear(slab->slot_bitmap, slot);
    slab->free_slots++;
    cache->total_free++;
    cache->total_in_use--;
    /* Keep the first small slab warm. Release large kmalloc blocks when idle. */
    if(slab->free_slots == slab->slot_count && (slab != cache->first_slab ||
                                                (cache->is_kmalloc && slab->order > 0)))
        discard_empty_slab(cache, slab);
    spin_unlock_irqrestore(&cache->lock, flags);
    return 1;
}

void *slab_cache_alloc(struct SlabCache *cache, unsigned long arg){
    unsigned long flags = spin_lock_irqsave(&cache->lock);
    if(!cache->total_free){
        struct Slab *slab = slab_create(cache);
        if(slab)
            attach_slab(cache, slab);
    }
    void *object = cache->total_free ? get_slab_slot(cache) : NULL;
    spin_unlock_irqrestore(&cache->lock, flags);
    if(!object || !cache->constructor) return object;
    void *initialized = cache->constructor(object, arg);
    if(initialized) return initialized;
    release_slot(cache, object, arg, 0);
    return NULL;
}

int slab_cache_free(struct SlabCache *cache, void *object, unsigned long arg){
    return release_slot(cache, object, arg, 1);
}

void *kmalloc(unsigned long size, unsigned long flags){
    (void)flags;
    for(int i = 0; i < KMALLOC_CACHE_COUNT; i++){
        if(kmalloc_caches[i].object_size >= size)
            return slab_cache_alloc(&kmalloc_caches[i], 0);
    }
    return NULL;
}

unsigned int kfree(void *object){
    struct Slab *slab = object_slab(object);
    if(!slab || !slab->owner->is_kmalloc) return 0;
    return slab_cache_free(slab->owner, object, 0);
}
