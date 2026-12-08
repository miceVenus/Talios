#include "memory.h"
#include "memory_internal.h"
#include "slab.h"
#include "vm.h"
#include "errno.h"

struct LocalMemManager kernel_mm;
extern char _data, _rodata, _bss, _ebss;
extern unsigned long _stack_start;

void memory_init(void){
    buddy_init();
    slab_init();
    vm_init();
}

/* Called on the boot CPU before publishing tasks. User roots share the
 * kernel half of this root, including entries used for later device maps. */
int mm_init_kernel(unsigned long addr_limit){
    unsigned long cr3 = GetCr3();
    unsigned long *root = PHY_TO_VIRT(PAGE_4K_ALIGN_DOWN(cr3));
    for(unsigned int i = PTRS_PER_PAGE / 2; i < PTRS_PER_PAGE; i++){
        if(root[i]) continue;
        void *table = kmalloc(PAGE_4K_SIZE, 0);
        if(!table) return -ENOMEM;
        memset(table, 0, PAGE_4K_SIZE);
        root[i] = VIRT_TO_PHY(table) | PEA_SUPERVISOR_TABLE;
    }
    root[0] = 0;
    kernel_mm.pgd         = (pml4t_t *)cr3;
    kernel_mm.StartCode   = MMS.StartCode;
    kernel_mm.EndCode     = MMS.EndCode;
    kernel_mm.StartData   = (unsigned long)&_data;
    kernel_mm.EndData     = MMS.EndData;
    kernel_mm.StartRoData = (unsigned long)&_rodata;
    kernel_mm.EndRoData   = MMS.EndRoData;
    kernel_mm.StartBrk    = MMS.StartBrk;
    kernel_mm.EndBrk      = addr_limit;
    kernel_mm.start_bss   = (unsigned long)&_bss;
    kernel_mm.end_bss     = (unsigned long)&_ebss;
    kernel_mm.StartStack  = _stack_start;
    return 0;
}
