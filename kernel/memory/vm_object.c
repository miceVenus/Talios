#include "vm_object.h"
#include "vm.h"
#include "memory_types.h"
#include "vfs.h"
#include "semaphore.h"
#include "errno.h"
#include "fcntl.h"
#include "swap.h"
#include "utils/hash_table.h"
#ifdef TALIOS_PAGER_CHECK
#include "buffer_cache.h"
#endif

// for file map this struct represent a file
// for ano shared map this struct represent pages that Task shared
struct vm_object {
    unsigned long refs;
    file *filp;

    // in this filp which seg has been mapped as page 
    // also cached page  
    struct List pages;

    struct HashTable offset2pages;
    
    // vma list which ref this object
    struct List vmas;
};

// page that mapped from a filp with a offset 
struct cached_page {
    
    // vma object pages
    struct List list;

    struct HashNode hash_node;
    
    // resident page in clock list
    struct List clock_link;

    struct vm_object *object;

    unsigned long offset;
    unsigned long slot;

    // this mapping is in memory?
    struct Page *page;

    int dirty;
    int referenced;
};

/* Lock order: ordinary file I/O -> VM -> page cache -> filesystem.
 * User copies may fault, so they run outside the page cache lock. */
static semaphore_t file_io_lock, page_cache_lock;
static struct List clock_list;
static unsigned long resident_pages;

void vm_cache_init(void){
    semaphore_init(&file_io_lock, 1);
    semaphore_init(&page_cache_lock, 1);
    ListInit(&clock_list);
}

static struct vm_object *get_object_locked(file *filp){
    struct vm_object *obj = filp ? filp->dentry->dir_node->mapping : NULL;
    if(!obj){
        obj = kmalloc(sizeof(*obj), 0);
        if(!obj) return NULL;
        memset(obj, 0, sizeof(*obj));
        obj->filp = filp;
        ListInit(&obj->pages);
        hash_table_init(&obj->offset2pages);
        ListInit(&obj->vmas);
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

struct vm_object *vm_object_get(file *filp){
    semaphore_acquire(&page_cache_lock);
    struct vm_object *obj = get_object_locked(filp);
    semaphore_release(&page_cache_lock);
    return obj;
}

static struct cached_page *find_page(struct vm_object *obj, unsigned long offset){
    if(!obj) return NULL;
    struct HashNode *node = hash_table_find(&obj->offset2pages, offset >> PAGE_4K_SHIFT);
    return node ? ContainerOf(node, struct cached_page, hash_node) : NULL;
}

static int vm_object_get_page_locked(vm_area_struct *vma, unsigned long addr, int writing, int fault, struct Page **out){
    struct vm_object *obj = vma->object;
    unsigned long offset = vma->file_offset + addr - vma->start;
    file *filp = obj->filp;
    
    if(filp && offset >= filp->dentry->dir_node->file_size) 
        return -EFAULT;

    // try to find a page which mapped this filp in offset of this obj
    struct cached_page *cached = find_page(obj, offset);
    // if not ok this offset is never mapped so map it
    // if so this page is still in mem? not? just swap io it

    if(!cached || !cached->page){
        struct Page *page = vm_new_data_page(fault || cached || filp);
        
        if(!page) 
            return -ENOMEM;
        
        char *buf = (char *)PHY_TO_VIRT(page->PhyAddr);
        
        if(cached){
            int rc = swap_io(cached->slot, page, 0);
            if(rc){ 
                page_put(page); 
                return rc; 
            }

            swap_put(cached->slot);
            cached->slot = 0;
        }else{
            memset(buf, 0, PAGE_4K_SIZE);
            
            if(filp){
                unsigned long bytes = min(PAGE_4K_SIZE, filp->dentry->dir_node->file_size - offset);
                long pos = offset;
                int n = filp->f_ops->read(filp, buf, bytes, &pos);
                if(n != (int)bytes){ 
                    page_put(page); 
                    return n < 0 ? n : -EIO; 
                }
            }

            cached = kmalloc(sizeof(*cached), 0);
            
            if(!cached){ 
                page_put(page); 
                return -ENOMEM; 
            }

            *cached = (struct cached_page){.object = obj, .offset = offset};
            ListForeAdd(&cached->list, &obj->pages);
            hash_table_insert(&obj->offset2pages, &cached->hash_node, offset >> PAGE_4K_SHIFT);
        }

        ListForeAdd(&cached->clock_link, &clock_list);
        resident_pages++;
        cached->page = page;
        page->backing = 1;
    }
    
    if(filp && writing && (vma->mmap_flags & MAP_SHARED)) 
        cached->dirty = 1;
    
    page_get(cached->page);

    *out = cached->page;
    return 0;
}

int vm_object_get_page(vm_area_struct *vma, unsigned long addr, int writing, int fault, struct Page **out){
    semaphore_acquire(&page_cache_lock);
    int rc = vm_object_get_page_locked(vma, addr, writing, fault, out);
    semaphore_release(&page_cache_lock);
    return rc;
}

static int writeback_page(struct cached_page *cached){
    
    if(!cached->dirty) 
        return 0;

    struct vm_object *obj = cached->object;
    file *filp = obj->filp;
    unsigned long size = filp->dentry->dir_node->file_size;
    
    if(cached->offset >= size) 
        return 0;

    /* Re-arm first-write faults under the VM lock and wait for
     * stale writable TLB entries before the filesystem snapshots the page. */
    for(struct List *link = obj->vmas.next; link != &obj->vmas; link = link->next){
        vm_area_struct *v = ContainerOf(link, vm_area_struct, object_link);
        
        if(!(v->mmap_flags & MAP_SHARED) || cached->offset < v->file_offset) 
            continue;

        unsigned long delta = cached->offset - v->file_offset;
        if(delta < v->end - v->start) 
            vm_writeprotect(v->vm_mm, v->start + delta, cached->page);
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
    
    if(!obj || !obj->filp) 
        return 0;

    for(struct List *p = obj->pages.next; p != &obj->pages; p = p->next){
        struct cached_page *cached = ContainerOf(p, struct cached_page, list);
        if(cached->offset < start || cached->offset >= end) 
            continue;
        
        int rc = writeback_page(cached);
        
        if(rc) 
            return rc;
    }
    return 0;
}

static void drop_cached_frame(struct cached_page *p){
    ListDelete(&p->clock_link);
    resident_pages--;
    p->page->backing = 0;
    page_put(p->page);
    p->page = NULL;
}

static void forget_page(struct cached_page *p){
    if(p->page) 
        drop_cached_frame(p);
    if(p->slot) 
        swap_put(p->slot);
    
    ListDelete(&p->list);
    hash_table_remove(&p->hash_node);
    kfree(p);
}

/* All aliases, including read-only private file aliases, participate.
 * A private COW copy has a different frame. */
static int visit_aliases(struct cached_page *p, int remove){
    struct List *head = &p->object->vmas;
    int accessed = 0;
    for(struct List *pos = head->next; pos != head; pos = pos->next){
        vm_area_struct *v = ContainerOf(pos, vm_area_struct, object_link);
        
        if(p->offset < v->file_offset) 
            continue;
        
        unsigned long delta = p->offset - v->file_offset;
        
        if(delta >= v->end - v->start) 
            continue;
        
        if(remove) 
            vm_drop_alias(v->vm_mm, v->start + delta, p->page);
        else 
            accessed |= vm_age_alias(v->vm_mm, v->start + delta, p->page);
    }
    return accessed;
}

static void put_object_locked(struct vm_object *obj);

static int evict_cached(struct cached_page *p){
    struct vm_object *obj = p->object;
    int young = visit_aliases(p, 0) || p->referenced;
    p->referenced = 0;
    
    if(young) 
        return 0;

    if(obj->filp){
        if(writeback_page(p)) 
            return 0;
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
    unsigned int freed = 0;
    semaphore_acquire(&page_cache_lock);
    /* The first revolution clears access bits; the second can reclaim. */
    unsigned long visits = 2 * resident_pages;
    while(visits-- && !ListIsEmpty(&clock_list) && freed < target){
        struct cached_page *p = ContainerOf(clock_list.next, struct cached_page, clock_link);
        ListDelete(&p->clock_link);
        ListForeAdd(&p->clock_link, &clock_list);
        freed += evict_cached(p);
    }
    semaphore_release(&page_cache_lock);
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

void vm_object_put(struct vm_object *obj){
    if(!obj) return;
    semaphore_acquire(&page_cache_lock);
    put_object_locked(obj);
    semaphore_release(&page_cache_lock);
}

void vm_object_link(vm_area_struct *vma){
    if(vma->object) ListForeAdd(&vma->object_link, &vma->object->vmas);
}

void vm_object_attach(vm_area_struct *vma){
    if(vma->object){
        vma->object->refs++;
        vm_object_link(vma);
    }
}

void vm_object_trim(struct vm_object *obj, unsigned long start, unsigned long end){
    if(!obj) return;
    semaphore_acquire(&page_cache_lock);
    struct List *p = obj->pages.next;
    while(p != &obj->pages){
        struct cached_page *page = ContainerOf(p, struct cached_page, list);
        p = p->next;
        if(page->offset < start || page->offset >= end) continue;
        struct List *link = obj->vmas.next;
        for(; link != &obj->vmas; link = link->next){
            vm_area_struct *v = ContainerOf(link, vm_area_struct, object_link);
            if(page->offset >= v->file_offset && page->offset - v->file_offset < v->end - v->start)
                break;
        }
        if(link != &obj->vmas) continue;
        if(writeback_page(page)) continue;
        forget_page(page);
    }
    semaphore_release(&page_cache_lock);
}

void vm_object_detach(vm_area_struct *vma){
    if(vma->object){
        ListDelete(&vma->object_link);
        vm_object_trim(vma->object, vma->file_offset, vma->file_offset + (vma->end - vma->start));
        vm_object_put(vma->object);
    }
}

int vm_object_sync(vm_area_struct *vma, unsigned long start, unsigned long end){
    if(!(vma->mmap_flags & MAP_SHARED) || !vma->object) return 0;
    struct vm_object *obj = vma->object;
    semaphore_acquire(&page_cache_lock);
    int rc = flush_object(obj, vma->file_offset + (start - vma->start),
                          vma->file_offset + (end - vma->start));
    semaphore_release(&page_cache_lock);
    return rc;
}

int vm_file_truncate(file *filp){
    index_node *inode = filp->dentry->dir_node;
    if(!inode->inode_ops->truncate) return -ENOSYS;
    semaphore_acquire(&file_io_lock);
    vm_lock();
    struct vm_object *obj = inode->mapping;
    semaphore_acquire(&page_cache_lock);
    int rc = inode->inode_ops->truncate(inode);
    if(obj && !inode->file_size){
        for(struct List *p = obj->vmas.next; p != &obj->vmas; p = p->next){
            vm_area_struct *v = ContainerOf(p, vm_area_struct, object_link);
            vm_unmap_pages(v->vm_mm, v->start, v->end);
        }
        obj->refs++;
        discard_pages(obj);
        put_object_locked(obj);
    }
    semaphore_release(&page_cache_lock);
    vm_unlock();
    semaphore_release(&file_io_lock);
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
    semaphore_acquire(&file_io_lock);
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
        semaphore_acquire(&page_cache_lock);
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
        semaphore_release(&page_cache_lock);
        if(rc <= 0) break;
        if(!write){
            int err = vm_copy_user(buf + done, scratch, rc, 1);
            if(err){ rc = err; break; }
        }
        filp->position = pos;
        done += rc;
        if((unsigned long)rc < bytes) break;
    }
    semaphore_release(&file_io_lock);
    kfree(scratch);
    return done ? (int)done : rc;
}

long vm_file_seek(file *filp, long offset, int whence){
    semaphore_acquire(&file_io_lock);
    long pos = filp->f_ops->lseek(filp, offset, whence);
    semaphore_release(&file_io_lock);
    return pos;
}
