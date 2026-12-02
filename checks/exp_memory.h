#ifndef TALIOS_EXPERIMENT_MEMORY_H
#define TALIOS_EXPERIMENT_MEMORY_H

enum memory_metric { RESIDENT_PAGES, COW_ALLOCATIONS, SHARED_FRAMES };

long exp_memory(unsigned long metric, unsigned long start, unsigned long length);

#endif
