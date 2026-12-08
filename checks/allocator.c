#include "memory.h"
#include "printk.h"
#include "slab.h"
#include "vm.h"
#include "memory_internal.h"


static void check(int condition, const char *operation){
    if(condition) return;
    ColorPrintfk(RED, BLACK, "VM FAIL allocator %s\n", operation);
    cli();
    for(;;) hlt();
}

static unsigned long destroyed;

static void *construct_slot(void *object, unsigned long arg){
    return arg ? object : NULL;
}

static void *destroy_slot(void *object, unsigned long arg){
    destroyed += arg;
    return object;
}

void check_allocator(void){
    unsigned long supply = buddy_free_normal_pages();
    /* The Bochs low-memory E820 range is smaller than one 2 MiB block. */
    check(alloc_page_big(ZONE_DMA_INDEX, 1, 0) == NULL, "empty buddy order");
    struct Page *block = alloc_page(ZONE_NORMAL_INDEX, 2, 0);
    check(block && block->allocation_order == 1, "contiguous two-page block");
    check(!free_page(block, 1) && free_page(block, 2), "release with original order");

    struct Page *vm = vm_new_data_page(1);
    check(vm && vm->RefCount == 1, "initial VM reference");
    check(!free_page(vm, 1), "direct free of VM frame");
    page_get(vm);
    check(vm->RefCount == 2, "second VM reference");
    page_put(vm);
    check(vm->RefCount == 1 && buddy_free_normal_pages() == supply - 1, "live VM frame");
    page_put(vm);
    check(buddy_free_normal_pages() == supply, "last VM reference");

    struct SlabCache *small = slab_cache_create(64, NULL, NULL, 0);
    check(small && small->first_slab->order == 0, "single-page small slab");
    void *object = slab_cache_alloc(small, 0);
    check(object && !kfree(object), "custom cache ownership");
    check(!free_page(small->first_slab->page, 1), "direct free of slab backing");
    check(slab_cache_free(small, object, 0) && slab_cache_destroy(small), "custom cache release");

    struct SlabCache *cache = slab_cache_create(64, construct_slot, destroy_slot, 0);
    check(cache && !slab_cache_alloc(cache, 0) && !cache->total_in_use && !destroyed,
          "failed constructor returns its slot");
    object = slab_cache_alloc(cache, 1);
    check(object && slab_cache_free(cache, object, 1) && destroyed == 1 &&
          slab_cache_destroy(cache), "constructed slot lifetime");

    unsigned long size = 32 * 1024;
    char *stack = kmalloc(size, 0);
    check(stack && (unsigned long)stack % size == 0, "kernel stack alignment");
    unsigned long pfn = PAGE_4K_INDEX(VIRT_TO_PHY(stack));
    struct Slab *owner = MMS.PagesGroup[pfn].slab;
    check(owner && MMS.PagesGroup[pfn + size / PAGE_4K_SIZE - 1].slab == owner,
          "tail page slab ownership");
    check(kfree(stack), "kernel stack release");
    ColorPrintfk(GREEN, BLACK, "ALLOCATOR PASS\n");
}
