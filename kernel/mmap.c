#include "mmap.h"
#include "errno.h"
#include "fcntl.h"
#include "task.h"
#include "swap.h"
#ifdef TALIOS_PAGER_CHECK
#include "buffer_cache.h"
#endif

#define VM_HEAP 1UL

enum { file_stripes = 16, page_buckets = 32 };

struct vm_object {
    struct file_stripe *bucket;
    unsigned long refs;
    file *filp;

    struct List pages, by_offset[page_buckets];
    struct List mappings;
    unsigned long mapped_shards, mappings_per_shard[NR_CPUS];
};

struct cached_page {
    struct List list;
    struct List hash_link, clock_link;
    struct vm_object *object;
    unsigned long offset, slot;
    struct Page *page;
    int dirty, referenced;
};

/* Ordinary syscall position/append lock -> layout (if needed) -> mm
 * shards in order -> backing stripe -> FAT allocation -> sector bucket.
 * Fault and writeback never acquire the ordinary syscall lock. */
struct file_stripe {
    semaphore_t io, data;
    struct List clock;
    unsigned long resident;
};
static struct file_stripe file_locks[file_stripes];

static struct file_stripe *stripe(const void *key){
    unsigned long n = (unsigned long)key;
    return &file_locks[((n >> 6) ^ (n >> 13)) % file_stripes];
}

static unsigned long alias_mask(struct vm_object *obj){
    return obj ? obj->mapped_shards : 0;
}

/* The layout lock protects both the alias list and its set of mm shards. */
static void link_mapping(vm_area_struct *vma){
    struct vm_object *obj = vma->object;
    unsigned int shard = vma->vm_mm->vm_shard;
    obj->mappings_per_shard[shard]++;
    obj->mapped_shards |= 1UL << shard;
    ListForeAdd(&vma->object_link, &obj->mappings);
}

static unsigned long range_mask(struct LocalMemManager *mm, unsigned long start, unsigned long end){
    unsigned long mask = 1UL << mm->vm_shard;
    for(struct List *p = mm->vma_list.next; p != &mm->vma_list; p = p->next){
        vm_area_struct *v = ContainerOf(p, vm_area_struct, list);
        if(v->start >= end) break;
        if(v->end > start) mask |= alias_mask(v->object);
    }
    return mask;
}

unsigned long vm_lock_range(struct LocalMemManager *mm, unsigned long start, unsigned long end){
    vm_layout_lock();
    unsigned long mask = range_mask(mm, start, end);
    vm_lock_mask(mask);
    return mask;
}

void vm_unlock_range(unsigned long mask){
    vm_unlock_mask(mask);
    vm_layout_unlock();
}

void vm_cache_init(void){
    for(int i = 0; i < file_stripes; i++){
        semaphore_init(&file_locks[i].io, 1);
        semaphore_init(&file_locks[i].data, 1);
        ListInit(&file_locks[i].clock);
    }
}

static struct vm_object *get_object_locked(file *filp){
    struct vm_object *obj = filp ? filp->dentry->dir_node->mapping : NULL;
    if(!obj){
        obj = kmalloc(sizeof(*obj), 0);
        if(!obj) return NULL;
        memset(obj, 0, sizeof(*obj));
        obj->bucket = stripe(filp ? (void *)filp->dentry->dir_node : (void *)obj);
        obj->filp = filp;
        ListInit(&obj->pages);
        for(int i = 0; i < page_buckets; i++) ListInit(&obj->by_offset[i]);
        ListInit(&obj->mappings);
        if(filp){
            file_get(filp);
            filp->dentry->dir_node->mapping = obj;
        }
    }else if((filp->mode & O_ACCMODE) == O_RDWR && (obj->filp->mode & O_ACCMODE) != O_RDWR){
        file_get(filp);
        file_put(obj->filp);
        obj->filp = filp;
    }
    obj->refs++;
    return obj;
}

static struct vm_object *get_object(file *filp){
    if(!filp) return get_object_locked(NULL);
    struct file_stripe *b = stripe(filp->dentry->dir_node);
    semaphore_acquire(&b->data);
    struct vm_object *obj = get_object_locked(filp);
    semaphore_release(&b->data);
    return obj;
}

static struct cached_page *find_page(struct vm_object *obj, unsigned long offset){
    if(!obj) return NULL;
    struct List *head = &obj->by_offset[(offset >> PAGE_4K_SHIFT) % page_buckets];
    for(struct List *p = head->next; p != head; p = p->next){
        struct cached_page *cached = ContainerOf(p, struct cached_page, hash_link);
        if(cached->offset == offset) return cached;
    }
    return NULL;
}

static int load_backing(vm_area_struct *vma, unsigned long addr, int writing, int fault, struct Page **out){
    struct vm_object *obj = vma->object;
    unsigned long offset = vma->file_offset + addr - vma->start;
    file *filp = obj->filp;
    if(filp && offset >= filp->dentry->dir_node->file_size) return -EFAULT;
    struct cached_page *cached = find_page(obj, offset);
    if(!cached || !cached->page){
        struct Page *page = !cached && !filp ? vm_new_data_page(fault) : AllocPage4K(ZONE_NORMAL_INDEX, 1, 0);
        if(!page) return -ENOMEM;
        char *buf = (char *)PHY_TO_VIRT(page->PhyAddr);
        if(cached){
            int rc = swap_io(cached->slot, page, 0);
            if(rc){ page_put(page); return rc; }
            swap_put(cached->slot);
            cached->slot = 0;
        }else{
            memset(buf, 0, PAGE_4K_SIZE);
            if(filp){
                unsigned long bytes = min(PAGE_4K_SIZE, filp->dentry->dir_node->file_size - offset);
                long pos = offset;
                int n = filp->f_ops->read(filp, buf, bytes, &pos);
                if(n != (int)bytes){ page_put(page); return n < 0 ? n : -EIO; }
            }
            cached = kmalloc(sizeof(*cached), 0);
            if(!cached){ page_put(page); return -ENOMEM; }
            *cached = (struct cached_page){.object = obj, .offset = offset};
            ListForeAdd(&cached->list, &obj->pages);
            ListForeAdd(&cached->hash_link, &obj->by_offset[(offset >> PAGE_4K_SHIFT) % page_buckets]);
        }
        struct file_stripe *bucket = obj->bucket;
        ListForeAdd(&cached->clock_link, &bucket->clock);
        bucket->resident++;
        cached->page = page;
        page->backing = 1;
    }
    if(filp && writing && (vma->mmap_flags & MAP_SHARED)) cached->dirty = 1;
    page_get(cached->page);
    *out = cached->page;
    return 0;
}

int vm_backing_page(vm_area_struct *vma, unsigned long addr, int writing, int fault, struct Page **out){
    semaphore_t *lock = &vma->object->bucket->data;
    semaphore_acquire(lock);
    int rc = load_backing(vma, addr, writing, fault, out);
    semaphore_release(lock);
    return rc;
}

static int writeback_page(struct cached_page *cached){
    if(!cached->dirty) return 0;
    struct vm_object *obj = cached->object;
    file *filp = obj->filp;
    unsigned long size = filp->dentry->dir_node->file_size;
    if(cached->offset >= size) return 0;
    /* The alias shards are locked. Re-arm first-write faults and wait for
     * stale writable TLB entries before the filesystem snapshots the page. */
    for(struct List *link = obj->mappings.next; link != &obj->mappings; link = link->next){
        vm_area_struct *v = ContainerOf(link, vm_area_struct, object_link);
        if(!(v->mmap_flags & MAP_SHARED) || cached->offset < v->file_offset) continue;
        unsigned long delta = cached->offset - v->file_offset;
        if(delta < v->end - v->start) vm_writeprotect(v->vm_mm, v->start + delta, cached->page);
    }
    unsigned long bytes = min(PAGE_4K_SIZE, size - cached->offset);
    long pos = cached->offset;
#ifdef TALIOS_PAGER_CHECK
    buffer_check_arm_writeback_error();
#endif
    int written = filp->f_ops->write(filp, (char *)PHY_TO_VIRT(cached->page->PhyAddr), bytes, &pos);
    if(written != (int)bytes) return written < 0 ? written : -EIO;
    cached->dirty = 0;
    return 0;
}

static int flush_object(struct vm_object *obj, unsigned long start, unsigned long end){
    if(!obj || !obj->filp) return 0;
    for(struct List *p = obj->pages.next; p != &obj->pages; p = p->next){
        struct cached_page *cached = ContainerOf(p, struct cached_page, list);
        if(cached->offset < start || cached->offset >= end) continue;
        int rc = writeback_page(cached);
        if(rc) return rc;
    }
    return 0;
}

static void drop_cached_frame(struct cached_page *p){
    ListDelete(&p->clock_link);
    p->object->bucket->resident--;
    p->page->backing = 0;
    page_put(p->page);
    p->page = NULL;
}

static void forget_page(struct cached_page *p){
    if(p->page) drop_cached_frame(p);
    if(p->slot) swap_put(p->slot);
    ListDelete(&p->list);
    ListDelete(&p->hash_link);
    kfree(p);
}

/* Called with the shards of the mapped address spaces. All aliases, including read-only private
 * file aliases, participate. A private COW copy has a different frame. */
static int visit_aliases(struct cached_page *p, int remove){
    struct List *head = &p->object->mappings;
    int accessed = 0;
    for(struct List *pos = head->next; pos != head; pos = pos->next){
        vm_area_struct *v = ContainerOf(pos, vm_area_struct, object_link);
        if(p->offset < v->file_offset) continue;
        unsigned long delta = p->offset - v->file_offset;
        if(delta >= v->end - v->start) continue;
        if(remove) vm_drop_alias(v->vm_mm, v->start + delta, p->page);
        else accessed |= vm_age_alias(v->vm_mm, v->start + delta, p->page);
    }
    return accessed;
}

static void put_object_locked(struct vm_object *obj);

static int evict_cached(struct cached_page *p){
    struct vm_object *obj = p->object;
    int young = visit_aliases(p, 0) || p->referenced;
    p->referenced = 0;
    if(young) return 0;
    if(obj->filp){
        if(writeback_page(p)) return 0;
        visit_aliases(p, 1);
        forget_page(p);
        if(!obj->refs && ListIsEmpty(&obj->pages)){
            /* Last close retained this object after an earlier I/O error. */
            obj->refs = 1;
            put_object_locked(obj);
        }
        PAGER_OBSERVED("file eviction");
    }else{
        unsigned long slot = swap_reserve();
        if(!slot) return 0;
        visit_aliases(p, 1);
        if(swap_io(slot, p->page, 1)){
            swap_put(slot);
            PAGER_OBSERVED("shared write rollback");
            return 0;
        }
        p->slot = slot;
        PAGER_OBSERVED("shared swapout");
        drop_cached_frame(p);
    }
    return 1;
}

unsigned int vm_reclaim_cache(unsigned int target){
    static unsigned int hand;
    unsigned int freed = 0;
    for(unsigned int n = 0; n < 2 * file_stripes && freed < target; n++){
        struct file_stripe *b = &file_locks[hand++ % file_stripes];
        semaphore_acquire(&b->data);
        unsigned long visits = b->resident;
        while(visits-- && !ListIsEmpty(&b->clock) && freed < target){
            struct cached_page *p = ContainerOf(b->clock.next, struct cached_page, clock_link);
            ListDelete(&p->clock_link);
            ListForeAdd(&p->clock_link, &b->clock);
            /* Layout ownership pins the candidate while we take the mm
             * shards before the backing lock. Other stripes can keep faulting. */
            semaphore_release(&b->data);
            unsigned long mask = alias_mask(p->object);
            vm_lock_mask(mask);
            semaphore_acquire(&b->data);
            freed += evict_cached(p);
            semaphore_release(&b->data);
            vm_unlock_mask(mask);
            semaphore_acquire(&b->data);
        }
        semaphore_release(&b->data);
    }
    return freed;
}

static void discard_pages(struct vm_object *obj){
    while(!ListIsEmpty(&obj->pages)){
        struct cached_page *p = ContainerOf(obj->pages.next, struct cached_page, list);
        forget_page(p);
    }
}

static void put_object_locked(struct vm_object *obj){
    if(!obj || --obj->refs) return;
    /* Keep a failed writeback reachable via the inode for a later retry. */
    if(flush_object(obj, 0, ~0UL)) return;
    discard_pages(obj);
    if(obj->filp){
        obj->filp->dentry->dir_node->mapping = NULL;
        file_put(obj->filp);
    }
    kfree(obj);
}

static void put_object(struct vm_object *obj){
    if(!obj) return;
    struct file_stripe *b = obj->bucket;
    semaphore_acquire(&b->data);
    put_object_locked(obj);
    semaphore_release(&b->data);
}

void vm_object_attach(vm_area_struct *vma){
    if(vma->object){
        vma->object->refs++;
        link_mapping(vma);
    }
}

static void trim_object(struct vm_object *obj, unsigned long start, unsigned long end){
    if(!obj) return;
    semaphore_acquire(&obj->bucket->data);
    struct List *p = obj->pages.next;
    while(p != &obj->pages){
        struct cached_page *page = ContainerOf(p, struct cached_page, list);
        p = p->next;
        if(page->offset < start || page->offset >= end) continue;
        struct List *link = obj->mappings.next;
        for(; link != &obj->mappings; link = link->next){
            vm_area_struct *v = ContainerOf(link, vm_area_struct, object_link);
            if(page->offset >= v->file_offset && page->offset - v->file_offset < v->end - v->start)
                break;
        }
        if(link != &obj->mappings) continue;
        if(writeback_page(page)) continue;
        forget_page(page);
    }
    semaphore_release(&obj->bucket->data);
}

void vm_object_detach(vm_area_struct *vma){
    if(vma->object){
        unsigned int shard = vma->vm_mm->vm_shard;
        if(!--vma->object->mappings_per_shard[shard])
            vma->object->mapped_shards &= ~(1UL << shard);
        ListDelete(&vma->object_link);
        trim_object(vma->object, vma->file_offset, vma->file_offset + (vma->end - vma->start));
        put_object(vma->object);
    }
}

static int valid_range(unsigned long addr, unsigned long len){
    return !(addr & (PAGE_4K_SIZE - 1)) && addr >= PAGE_4K_SIZE &&
           addr < USER_LIMIT && len && len <= USER_LIMIT - addr;
}

static int sync_vma(vm_area_struct *vma, unsigned long start, unsigned long end){
    if(!(vma->mmap_flags & MAP_SHARED) || !vma->object) return 0;
    struct vm_object *obj = vma->object;
    semaphore_acquire(&obj->bucket->data);
    int rc = flush_object(obj, vma->file_offset + (start - vma->start),
                          vma->file_offset + (end - vma->start));
    semaphore_release(&obj->bucket->data);
    return rc;
}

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
        int rc = sync_vma(v, max(start, v->start), min(end, v->end));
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
            trim_object(v->object, from, to);
        }else if(end < v->end){
            v->file_offset += end - v->start;
            v->start = end;
            trim_object(v->object, from, to);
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
        if(!valid_range(addr, len)) return -EINVAL;
    }else{
        addr = PAGE_4K_ALIGN_DOWN(addr);
        if(!range_is_free(mm, addr, len)) addr = find_unmapped_area(mm, len);
        if((long)addr < 0) return addr;
    }

    vm_area_struct *v = kmalloc(sizeof(*v), 0);
    if(!v) return -ENOMEM;
    *v = (vm_area_struct){.start = addr, .end = addr + len, .prot = prot,
                          .mmap_flags = flags, .file_offset = offset};

    if(filp || type == MAP_SHARED){
        v->object = get_object(filp);
        if(!v->object){ kfree(v); return -ENOMEM; }
    }

    int rc = 0;
    if(flags & MAP_FIXED) rc = unmap_locked(mm, addr, addr + len);
    if(!rc) rc = insert_vma(mm, v);
    if(rc != 1){
        put_object(v->object);
        kfree(v);
        return rc < 0 ? (unsigned long)rc : (unsigned long)-EINVAL;
    }
    if(v->object) link_mapping(v);
    return addr;
}

unsigned long vm_map(struct LocalMemManager *mm, file *filp, unsigned long addr,
                     unsigned long len, unsigned long prot, unsigned long flags,
                     unsigned long offset){
    vm_layout_lock();
    unsigned long mask = 1UL << mm->vm_shard;
    if((flags & MAP_FIXED) && valid_range(addr, len))
        mask = range_mask(mm, addr, addr + PAGE_4K_ALIGN_UP(len));
    vm_lock_mask(mask);
    unsigned long result = map_locked(mm, filp, addr, len, prot, flags, offset);
    vm_unlock_range(mask);
    return result;
}

long vm_unmap(struct LocalMemManager *mm, unsigned long addr, unsigned long len){
    if(!valid_range(addr, len)) return -EINVAL;
    unsigned long mask = vm_lock_range(mm, addr, addr + PAGE_4K_ALIGN_UP(len));
    int rc = unmap_locked(mm, addr, addr + PAGE_4K_ALIGN_UP(len));
    vm_unlock_range(mask);
    return rc;
}

long vm_sync(struct LocalMemManager *mm, unsigned long addr, unsigned long len){
    if(!valid_range(addr, len)) return -EINVAL;
    unsigned long end = addr + PAGE_4K_ALIGN_UP(len);
    unsigned long mask = vm_lock_range(mm, addr, end);
    int rc = 0;
    while(addr < end){
        vm_area_struct *v = find_vma(mm, addr);
        if(!v || addr < v->start){ rc = -ENOMEM; break; }
        unsigned long next = min(end, v->end);
        rc = sync_vma(v, addr, next);
        if(rc) break;
        addr = next;
    }
    vm_unlock_range(mask);
    return rc;
}

unsigned long vm_brk(struct LocalMemManager *mm, unsigned long addr){
    if(!addr){
        vm_lock(mm);
        unsigned long end = mm->EndBrk;
        vm_unlock(mm);
        return end;
    }
    vm_layout_lock();
    unsigned long old = mm->EndBrk;
    unsigned long mask = addr < old ? range_mask(mm, addr, old) : 1UL << mm->vm_shard;
    vm_lock_mask(mask);
    unsigned long result = old;
    if(addr < mm->StartBrk || addr > USER_LIMIT){ result = -ENOMEM; goto out; }

    unsigned long end = PAGE_4K_ALIGN_UP(addr);
    if(end < old){
        int rc = unmap_locked(mm, end, old);
        if(rc){ result = rc; goto out; }
    }else if(end > old){
        if(!range_is_free(mm, old, end - old)){ result = -ENOMEM; goto out; }
        vm_area_struct *last = find_vma(mm, old - 1);
        if(last && last->end == old && last->flags == VM_HEAP){
            last->end = end;
        }else{
            result = map_locked(mm, NULL, old, end - old, PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, 0);
            if((long)result < 0) goto out;
            find_vma(mm, old)->flags = VM_HEAP;
        }
    }
    result = mm->EndBrk = end;
out:
    vm_unlock_range(mask);
    return result;
}

int vm_file_truncate(file *filp){
    index_node *inode = filp->dentry->dir_node;
    if(!inode->inode_ops->truncate) return -ENOSYS;
    struct file_stripe *b = stripe(inode);
    semaphore_acquire(&b->io);
    vm_layout_lock();
    struct vm_object *obj = inode->mapping;
    unsigned long mask = alias_mask(obj);
    vm_lock_mask(mask);
    semaphore_acquire(&b->data);
    int rc = inode->inode_ops->truncate(inode);
    if(obj && !inode->file_size){
        for(struct List *p = obj->mappings.next; p != &obj->mappings; p = p->next){
            vm_area_struct *v = ContainerOf(p, vm_area_struct, object_link);
            vm_unmap_pages(v->vm_mm, v->start, v->end);
        }
        obj->refs++;
        discard_pages(obj);
        put_object_locked(obj);
    }
    semaphore_release(&b->data);
    vm_unlock_range(mask);
    semaphore_release(&b->io);
    return rc;
}

/* Ordinary I/O and mapped I/O use the same contents for a cached file page.
 * The filesystem sees kernel buffers and independent explicit offsets. */
int vm_file_io(file *filp, char *buf, unsigned long count, int write){
    if(!count) return 0;
    if(!verify_area((unsigned char *)buf, count)) return -EFAULT;
    char *scratch = kmalloc(PAGE_4K_SIZE, 0);
    if(!scratch) return -ENOMEM;
    index_node *inode = filp->dentry->dir_node;
    struct file_stripe *bucket = stripe(inode);
    semaphore_acquire(&bucket->io);
    unsigned long done = 0;
    if(write && (filp->mode & O_APPEND)) filp->position = inode->file_size;
    int rc = 0;
    count = min(count, (unsigned long)__INT_MAX__);
    while(done < count){
        long pos = filp->position;
        if(pos < 0){ rc = -EINVAL; break; }
        unsigned long offset = (unsigned long)pos & (PAGE_4K_SIZE - 1);
        unsigned long bytes = min(count - done, PAGE_4K_SIZE - offset);
        if(write){
            rc = vm_copy_user(buf + done, scratch, bytes, 0);
            if(rc) break;
        }else{
            if((unsigned long)pos >= inode->file_size) break;
            bytes = min(bytes, inode->file_size - pos);
        }
        semaphore_acquire(&bucket->data);
        struct cached_page *p = find_page(inode->mapping, PAGE_4K_ALIGN_DOWN(pos));
        if(p) p->referenced = 1;
        char *cached = p ? (char *)PHY_TO_VIRT(p->page->PhyAddr) + offset : NULL;
        if(write){
            rc = filp->f_ops->write(filp, scratch, bytes, &pos);
            if(rc > 0 && cached) memcopy(scratch, cached, rc);
        }else if(cached){
            memcopy(cached, scratch, bytes);
            rc = bytes;
            pos += bytes;
        }else{
            rc = filp->f_ops->read(filp, scratch, bytes, &pos);
        }
        semaphore_release(&bucket->data);
        if(rc <= 0) break;
        if(!write){
            int err = vm_copy_user(buf + done, scratch, rc, 1);
            if(err){ rc = err; break; }
        }
        filp->position = pos;
        done += rc;
        if((unsigned long)rc < bytes) break;
    }
    semaphore_release(&bucket->io);
    kfree(scratch);
    return done ? (int)done : rc;
}

long vm_file_seek(file *filp, long offset, int whence){
    struct file_stripe *bucket = stripe(filp->dentry->dir_node);
    semaphore_acquire(&bucket->io);
    long pos = filp->f_ops->lseek(filp, offset, whence);
    semaphore_release(&bucket->io);
    return pos;
}
