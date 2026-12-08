#ifndef TALIOS_MEMORY_TYPES_H
#define TALIOS_MEMORY_TYPES_H

#include "page.h"
#include "spin_lock.h"

struct Slab;

#define MAX_ORDER       11
#define MAX_GMD_LEN     32
#define MEM_STRUCT_ADDR 0xffff800000007e00

// Set a Small Mem Gap
#define MEM_GAP_ALIGN(addr)  (((unsigned long)(addr) + (sizeof(long) << 3)) & (~(sizeof(long) - 1)))

#define ALIGN_WITH_LONG(num)    (((num) + sizeof(long) - 1) & (~(sizeof(long) - 1)))

struct free_area{
    struct List free_list;
    unsigned long nr_free;
};

struct E820{
    unsigned long address;
    unsigned long length;
    unsigned int  type;
}__attribute__((packed));

struct GlobalMemManager{
    struct E820 descriptor[MAX_GMD_LEN];
    unsigned int GMDLength;

    struct Page*    PagesGroup;
    unsigned long   PagesCount;
    unsigned long   PagesLength;

    struct Zone*    ZonesGroup;
    unsigned long   ZonesCount;
    unsigned long   ZonesLength;


    // Kernel Level
    unsigned long   StartCode;
    unsigned long   EndCode;
    unsigned long   EndData;
    unsigned long   EndRoData;
    unsigned long   StartBrk;

    // MemPageManagerStruct End
    unsigned long   EndStruct;
};


extern struct GlobalMemManager MMS;

typedef unsigned long pml4t_t ;

struct LocalMemManager{
    pml4t_t *pgd;
    unsigned long users;

    // all of this is addr
    unsigned long StartCode,    EndCode;
    unsigned long StartData,    EndData;

    unsigned long StartRoData,  EndRoData;
    unsigned long StartBrk,     EndBrk;

    unsigned long start_bss,    end_bss;

    unsigned long StartStack;

    struct List vma_list;
    unsigned long mmap_base;
    struct List reclaim_link;
    unsigned long clock_addr;
};


struct Zone{
    struct Page *   PagesGroup;
    unsigned long   PagesCount;

    unsigned long   ZoneStartAddr;
    unsigned long   ZoneEndAddr;
    unsigned long   ZoneLength;
    unsigned long   Attribute;

    struct GlobalMemManager * GMM;
    SpinLock_T lock;
    struct free_area free_area[MAX_ORDER];

    unsigned long   PageUsingCount;
    unsigned long   PageFreeCount;  /* Includes reusable pages in the PCP pools. */

    unsigned long   TotalPagesLink;
};

struct Page{
    struct Zone *   ZoneStruct;
    unsigned long   PhyAddr;
    unsigned long   Attribute;
    unsigned long   RefCount;      /* Live references on the allocation head. */
    struct Slab *slab;

    signed char allocation_order, free_order;
    unsigned char backing;
    unsigned char   reserved;   

    struct List     buddy_list;
};

#endif
