#include "vm_object.h"
#include "vm.h"
#include "memory_types.h"
#include "vfs.h"
#include "errno.h"
#include "fcntl.h"

#define VM_HEAP 1UL

/* Reserve split metadata and complete fallible I/O before editing any VMA. */
static int unmap_locked(struct LocalMemManager *mm, unsigned long start, unsigned long end){
    struct List *head = &mm->vma_list;
    struct List *first = head;
    vm_area_struct *right = NULL;
    for(struct List *pos = head->next; pos != head; pos = pos->next){
        vm_area_struct *v = ContainerOf(pos, vm_area_struct, list);
        if(v->end <= start) continue;
        if(v->start >= end) break;
        if(first == head) first = pos;
        int rc = vm_object_sync(v, max(start, v->start), min(end, v->end));
        if(rc) return rc;
        if(v->start < start && end < v->end){
            right = kmalloc(sizeof(*right), 0);
            if(!right) return -ENOMEM;
            *right = *v;
        }
    }

    vm_unmap_pages(mm, start, end);
    while(first != head){
        vm_area_struct *v = ContainerOf(first, vm_area_struct, list);
        if(v->start >= end) break;
        first = first->next;
        unsigned long from = v->file_offset + (max(start, v->start) - v->start);
        unsigned long to = v->file_offset + (min(end, v->end) - v->start);
        if(v->start < start){
            if(right){
                right->file_offset += end - v->start;
                right->start = end;
                vm_object_attach(right);
                ListBackAdd(&v->list, &right->list);
            }
            v->end = start;
            vm_object_trim(v->object, from, to);
        }else if(end < v->end){
            v->file_offset += end - v->start;
            v->start = end;
            vm_object_trim(v->object, from, to);
        }else{
            ListDelete(&v->list);
            vm_object_detach(v);
            kfree(v);
        }
    }
    return 0;
}

static unsigned long map_locked(struct LocalMemManager *mm, file *filp, unsigned long addr,
                                unsigned long len, unsigned long prot, unsigned long flags,
                                unsigned long offset){
    int type = flags & (MAP_SHARED | MAP_PRIVATE);
    if(!len || len > USER_LIMIT || (offset & (PAGE_4K_SIZE - 1)) ||
       (prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) ||
       (flags & ~(MAP_PRIVATE | MAP_SHARED | MAP_FIXED | MAP_ANONYMOUS)) ||
       (type != MAP_PRIVATE && type != MAP_SHARED)) return -EINVAL;
    len = PAGE_4K_ALIGN_UP(len);

    if(offset > (unsigned long)__LONG_MAX__ - len) 
        return -EOVERFLOW;

    if(flags & MAP_ANONYMOUS){ 
        filp = NULL; 
        offset = 0; 
    }else{
        if(!filp) 
            return -EBADF;
        if(filp->dentry->dir_node->attribute != FS_ATTR_FILE || !filp->f_ops->read) 
            return -ENODEV;
        unsigned long mode = filp->mode & O_ACCMODE;
        if(mode == O_WONLY || (type == MAP_SHARED && (prot & PROT_WRITE) &&
            (mode != O_RDWR || !filp->f_ops->write))) return -EACCES;
    }

    if(flags & MAP_FIXED){
        if(!vma_valid_range(addr, len)) return -EINVAL;
    }else{
        addr = PAGE_4K_ALIGN_DOWN(addr);
        if(!vma_range_free(mm, addr, len)) addr = vma_find_gap(mm, len);
        if((long)addr < 0) return addr;
    }

    vm_area_struct *v = kmalloc(sizeof(*v), 0);
    if(!v) return -ENOMEM;
    *v = (vm_area_struct){.start = addr, .end = addr + len, .prot = prot,
                          .mmap_flags = flags, .file_offset = offset};

    if(filp || type == MAP_SHARED){
        v->object = vm_object_get(filp);
        if(!v->object){ kfree(v); return -ENOMEM; }
    }

    int rc = 0;
    if(flags & MAP_FIXED) rc = unmap_locked(mm, addr, addr + len);
    if(!rc) rc = vma_insert(mm, v);
    if(rc){
        vm_object_put(v->object);
        kfree(v);
        return rc;
    }
    vm_object_link(v);
    return addr;
}

unsigned long vm_map(struct LocalMemManager *mm, file *filp, unsigned long addr,
                     unsigned long len, unsigned long prot, unsigned long flags,
                     unsigned long offset){
    vm_lock();
    unsigned long result = map_locked(mm, filp, addr, len, prot, flags, offset);
    vm_unlock();
    return result;
}

long vm_unmap(struct LocalMemManager *mm, unsigned long addr, unsigned long len){
    if(!vma_valid_range(addr, len)) return -EINVAL;
    vm_lock();
    int rc = unmap_locked(mm, addr, addr + PAGE_4K_ALIGN_UP(len));
    vm_unlock();
    return rc;
}

long vm_sync(struct LocalMemManager *mm, unsigned long addr, unsigned long len){
    if(!vma_valid_range(addr, len)) return -EINVAL;
    unsigned long end = addr + PAGE_4K_ALIGN_UP(len);
    vm_lock();
    int rc = 0;
    while(addr < end){
        vm_area_struct *v = vma_find(mm, addr);
        if(!v || addr < v->start){ rc = -ENOMEM; break; }
        unsigned long next = min(end, v->end);
        rc = vm_object_sync(v, addr, next);
        if(rc) break;
        addr = next;
    }
    vm_unlock();
    return rc;
}

unsigned long vm_brk(struct LocalMemManager *mm, unsigned long addr){
    vm_lock();
    unsigned long old = mm->EndBrk;
    unsigned long result = old;
    if(!addr) goto out;
    if(addr < mm->StartBrk || addr > USER_LIMIT){ result = -ENOMEM; goto out; }

    unsigned long end = PAGE_4K_ALIGN_UP(addr);
    if(end < old){
        int rc = unmap_locked(mm, end, old);
        if(rc){ result = rc; goto out; }
    }else if(end > old){
        if(!vma_range_free(mm, old, end - old)){ result = -ENOMEM; goto out; }
        vm_area_struct *last = vma_find(mm, old - 1);
        if(last && last->end == old && last->flags == VM_HEAP){
            last->end = end;
        }else{
            result = map_locked(mm, NULL, old, end - old, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
            if((long)result < 0) goto out;
            vma_find(mm, old)->flags = VM_HEAP;
        }
    }
    result = mm->EndBrk = end;
out:
    vm_unlock();
    return result;
}
