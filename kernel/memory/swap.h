#ifndef TALIOS_SWAP_H
#define TALIOS_SWAP_H
#ifdef TALIOS_PAGER_CHECK
#include "printk.h"
#define PAGER_OBSERVED(event) do { static int seen; \
    if(!__atomic_exchange_n(&seen, 1, __ATOMIC_RELAXED)) \
        ColorPrintfk(GREEN, BLACK, "PAGER " event "\n"); } while(0)
#else
#define PAGER_OBSERVED(event) ((void)0)
#endif
struct Page;
/* Slot zero is the empty sentinel. reserve returns one owned reference;
 * fork may share the disk copy with get, and the last put recycles the slot.
 * A live caller reference is required throughout swap_io. */
int swap_available(void);
unsigned long swap_reserve(void);
void swap_get(unsigned long slot);
void swap_put(unsigned long slot);
int swap_io(unsigned long slot, struct Page *page, int write);
#endif
