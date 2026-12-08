#include "vm_object.h"
#include "memory.h"
#include "memory_types.h"
#include "errno.h"

void vma_init(struct LocalMemManager *mm){
    ListInit(&mm->vma_list);
    mm->mmap_base = DEFAULT_MMAP_BASE;
}

void vma_destroy_all(struct LocalMemManager *mm){
    while(!ListIsEmpty(&mm->vma_list)){
        vm_area_struct *area = ContainerOf(mm->vma_list.next, vm_area_struct, list);
        ListDelete(&area->list);
        vm_object_detach(area);
        kfree(area);
    }
}

/* dst is a newly allocated, empty address space. mm_fork releases all
 * attached VMAs and frames through mm_put if any part of cloning fails. */
int vma_clone_all(struct LocalMemManager *src, struct LocalMemManager *dst){
    for(struct List *pos = src->vma_list.next; pos != &src->vma_list; pos = pos->next){
        vm_area_struct *area = ContainerOf(pos, vm_area_struct, list);
        vm_area_struct *copy = kmalloc(sizeof(*copy), 0);
        if(!copy) return -ENOMEM;
        *copy = *area;
        copy->vm_mm = dst;
        vm_object_attach(copy);
        ListForeAdd(&copy->list, &dst->vma_list);
    }
    return 0;
}

vm_area_struct *vma_find(struct LocalMemManager *mm, unsigned long addr){
    for(struct List *node = mm->vma_list.next; node != &mm->vma_list; node = node->next){
        vm_area_struct *area = ContainerOf(node, vm_area_struct, list);
        /* Linux find_vma() returns the first VMA whose end is after addr.
         * The caller must still check addr >= vma->start when it needs an
         * actual containment test. */
        if(addr < area->end) return area;
    }
    return NULL;
}

int vma_valid_range(unsigned long start, unsigned long len){
    return !(start & (PAGE_4K_SIZE - 1)) && start >= PAGE_4K_SIZE &&
           start < USER_LIMIT && len && len <= USER_LIMIT - start;
}

int vma_insert(struct LocalMemManager *mm, vm_area_struct *area){
    if(area->end <= area->start || (area->end & (PAGE_4K_SIZE - 1)) ||
       !vma_valid_range(area->start, area->end - area->start)) return -EINVAL;

    vm_area_struct *next = vma_find(mm, area->start);
    if(next && area->end > next->start) return -EEXIST;
    area->vm_mm = mm;
    ListForeAdd(&area->list, next ? &next->list : &mm->vma_list);
    return 0;
}

int vma_range_free(struct LocalMemManager *mm, unsigned long start, unsigned long len){
    if(!vma_valid_range(start, len)) return 0;
    vm_area_struct *next = vma_find(mm, start);
    return !next || start + len <= next->start;
}

static unsigned long find_gap_from(struct LocalMemManager *mm, unsigned long cur, unsigned long len){
    struct List *head = &mm->vma_list;
    for(struct List *pos = head->next; pos != head; pos = pos->next){
        vm_area_struct *area = ContainerOf(pos, vm_area_struct, list);
        if(area->end <= cur) continue;
        if(area->start >= cur && len <= area->start - cur) return cur;
        cur = area->end;
    }
    return len <= USER_LIMIT - cur ? cur : (unsigned long)-ENOMEM;
}

unsigned long vma_find_gap(struct LocalMemManager *mm, unsigned long len){
    if(!len || (len & (PAGE_4K_SIZE - 1)) || len > USER_LIMIT - PAGE_4K_SIZE)
        return -ENOMEM;
    unsigned long addr = find_gap_from(mm, mm->mmap_base, len);
    if((long)addr < 0) addr = find_gap_from(mm, PAGE_4K_SIZE, len);
    return addr;
}
