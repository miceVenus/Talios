#include "swap.h"
#include "disk.h"
#include "memory.h"
#include "spin_lock.h"
#ifdef TALIOS_PAGER_CHECK
#include "memory_types.h"
#endif
#include "errno.h"
#include "printk.h"

enum { 
    sectors_per_page = PAGE_4K_SIZE / 512 
};

static SpinLock_T slots_lock;

/* A live slot counts PTE/object references. A free slot links to the next
 * free one; allocation stays O(1) even when one slot is left. */
static union swap_slot { 
    unsigned int refs, next; 
} *slots;

static unsigned int free_head;
static unsigned long first_sector;

/* Only a separately provisioned extent AFTER the FAT volume, bearing our
 * format signature, may be written. Never infer free space from FAT entries. */
void swap_init(unsigned long volume_sectors){
    disk_device_info info;
    
    if(!ide_ioctl(ATA_GET_DISK_ID_CMD, (long)&info)) 
        return;
    
    unsigned long capacity = info.max_logic_sectors_48;
    
    if(!capacity) 
        capacity = info.max_logic_sectors_28;
    
    if(volume_sectors >= capacity) 
        return;
    
    struct {
        char magic[8];
        unsigned int pages;
        unsigned char padding[500];
    } header;

    if(!ide_transfer(ATA_READ_CMD, volume_sectors, 1, (unsigned char *)&header)) 
        return;
    
    for(int i = 0; i < 8; i++) 
        if(header.magic[i] != "TALSWAP1"[i]) 
            return;

    unsigned long blocks = (unsigned long)header.pages * sectors_per_page;
    if(!blocks || blocks + sectors_per_page > capacity - volume_sectors) 
        return;
    
    /* kmalloc supports objects up to 1 MiB. Slot zero means no backing. */
    unsigned long n = min((unsigned long)header.pages, (1UL << 20) / sizeof(*slots) - 1);
    slots = kmalloc((n + 1) * sizeof(*slots), 0);
    if(!slots) 
        return;
    
    for(unsigned long i = 1; i <= n; i++) 
        slots[i].next = i < n ? i + 1 : 0;
    
    first_sector = volume_sectors + sectors_per_page;
    __atomic_store_n(&free_head, 1, __ATOMIC_RELEASE);
    
    ColorPrintfk(GREEN, BLACK, "VM swap %D pages\n", n);
#ifdef TALIOS_PAGER_CHECK
    for(unsigned long i = 1; i <= n; i++){
        if(swap_reserve() != i){ ColorPrintfk(RED, BLACK, "PAGER FAIL slot allocation\n"); return; }
    }
    swap_get(n);
    swap_put(n);
    if(swap_reserve()){ ColorPrintfk(RED, BLACK, "PAGER FAIL live slot reused\n"); return; }
    swap_put(n);
    if(swap_reserve() != n){ ColorPrintfk(RED, BLACK, "PAGER FAIL freed slot lost\n"); return; }
    for(unsigned long i = 1; i <= n; i++) swap_put(i);
    PAGER_OBSERVED("slot exhaustion");
#endif
}

int swap_available(void){ 
    return __atomic_load_n(&free_head, __ATOMIC_ACQUIRE) != 0; 
}

unsigned long swap_reserve(void){
    unsigned long flags = spin_lock_irqsave(&slots_lock);
    unsigned int id = free_head;
    if(id){
        __atomic_store_n(&free_head, slots[id].next, __ATOMIC_RELEASE);
        slots[id].refs = 1;
    }
    spin_unlock_irqrestore(&slots_lock, flags);
    return id;
}

void swap_get(unsigned long id){
    unsigned long flags = spin_lock_irqsave(&slots_lock);
    slots[id].refs++;
    spin_unlock_irqrestore(&slots_lock, flags);
}

void swap_put(unsigned long id){
    unsigned long flags = spin_lock_irqsave(&slots_lock);
    if(!--slots[id].refs){
        slots[id].next = free_head;
        __atomic_store_n(&free_head, id, __ATOMIC_RELEASE);
    }
    spin_unlock_irqrestore(&slots_lock, flags);
}

int swap_io(unsigned long slot, struct Page *page, int write){
#ifdef TALIOS_PAGER_CHECK
    /* Fail one outgoing write of each kind. Preserve both the resident
     * data and the slot accounting so the workload can subsequently retry. */
    static int failed[2];
    if(write && !__atomic_exchange_n(&failed[!!page->backing], 1, __ATOMIC_RELAXED))
        return -EIO;
#endif
    unsigned long sector = first_sector + (slot - 1) * sectors_per_page;
    return ide_transfer(write ? ATA_WRITE_CMD : ATA_READ_CMD, sector, sectors_per_page,
                        (unsigned char *)PHY_TO_VIRT(page_phys_addr(page))) ? 0 : -EIO;
}
