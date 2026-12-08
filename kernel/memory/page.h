#ifndef TALIOS_PAGE_H
#define TALIOS_PAGE_H

// ONLY MAP FIRST 10MB FROM PAGE_OFFSET TO PHYSIC 0x0
#define PTRS_PER_PAGE   512
#define PAGE_OFFSET     ((unsigned long)0xffff800000000000)
#define PAGE_GDT_SHIFT  39
#define PAGE_1G_SHIFT   30
#define PAGE_2M_SHIFT   21
#define PAGE_4K_SHIFT   12

#define PAGE_1G_SIZE    (1UL << PAGE_1G_SHIFT)
#define PAGE_2M_SIZE    (1UL << PAGE_2M_SHIFT)
#define PAGE_4K_SIZE    (1UL << PAGE_4K_SHIFT)

#define PAGE_2M_MASK    (~ (PAGE_2M_SIZE - 1))
#define PAGE_4K_MASK    (~ (PAGE_4K_SIZE - 1))

// means smaller
#define PAGE_2M_ALIGN_DOWN(addr) ((unsigned long)(addr) & PAGE_2M_MASK)
#define PAGE_4K_ALIGN_DOWN(addr) ((unsigned long)(addr) & PAGE_4K_MASK)

// means bigger
#define PAGE_2M_ALIGN_UP(addr) (((unsigned long)(addr) + PAGE_2M_SIZE - 1) & PAGE_2M_MASK)
#define PAGE_4K_ALIGN_UP(addr) (((unsigned long)(addr) + PAGE_4K_SIZE - 1) & PAGE_4K_MASK)

#define VIRT_TO_PHY(addr)   ((unsigned long)(addr) - PAGE_OFFSET)
#define PHY_TO_VIRT(addr)   ((unsigned long *)((unsigned long)(addr) + PAGE_OFFSET))

#define PAGE_2M_INDEX(Paddr)             ((Paddr) >> PAGE_2M_SHIFT)
#define PAGE_4K_INDEX(phy_addr)          ((phy_addr) >> PAGE_4K_SHIFT)

#define PATTR(attr)     (1UL << (attr))

#define SetPML4E(PML4, PML4E, flags)    (*(PML4) = ((PML4E) | (flags)))
#define SetPDPTE(PDPT, PDPTE, flags)    (*(PDPT) = ((PDPTE) | (flags)))
#define SetPDE(PD, PDE, flags)          (*(PD) = ((PDE) | (flags)))




enum PageAttribute{
    // mapped = 1 or unmapped = 0
    PG_PTABLE_MAPPED = 0 ,

    // Is Used In Init Code?
    PG_KERNEL_INIT      , 

    PG_ACTIVE           ,

    // Is Used In Kernel?
    PG_KERNEL           ,

    PG_REFERENCED       ,

    // Is Shared Or Only Page?
    PG_K_SHARE_To_U     ,

    // Is Used In Device?
    PG_DEVICE           ,

    // SHARED PAGE
    PG_SHARED,
    PG_VM_DATA          /* A shareable, order-0 VM data frame. */
};

enum PageTableEntryAttribute{
    // 0 1    2   3   4   5  6  7       8  9 ~ 11
    // P R/W  U/S PWT PCD A  D  PAT/PS  G  AVL

    PEA_PRESENT             = (1UL << 0),
    PEA_READ_WRITE          = (1UL << 1),
    PEA_IS_USER             = (1UL << 2),
    PEA_WRITE_THROUGH       = (1UL << 3),
    PEA_CACHE_DISABLE       = (1UL << 4),
    PEA_PAGE_SIZE           = (1UL << 7),
    PEA_ACCESSED            = (1UL << 5),
    PEA_SWAPPED             = (1UL << 10),
    PEA_COW                 = (1UL << 9),
    PEA_NO_EXEC             = (1UL << 63),

    PEA_USER_TABLE          = PEA_PRESENT | PEA_READ_WRITE | PEA_IS_USER,
    PEA_USER_PAGE           = PEA_USER_TABLE,
    PEA_USER_ENTRY          = PEA_USER_TABLE | PEA_PAGE_SIZE, 
    PEA_SUPERVISOR_TABLE    = PEA_PRESENT | PEA_READ_WRITE,
    PEA_SUPERVISOR_ENTRY    = PEA_SUPERVISOR_TABLE | PEA_PAGE_SIZE
};

enum ZONE_INDEX{
    ZONE_NORMAL_INDEX = 0   ,
    ZONE_UNMAPED_INDEX      ,
    ZONE_DMA_INDEX          ,
};

#endif
