#include "exp_memory.h"
#include "../user/mman.h"
#include "../user/stdio.h"
#include "../user/unistd.h"

__asm__(".pushsection .text.entry,\"ax\"\n jmp main\n .popsection");

/* Counts cover the test VMA only. Resident pages are present 4 KiB leaves,
 * excluding the page tables, stack, and allocator metadata. The parent pins
 * every original frame while the child measures cumulative private copies. */
enum { page_size = 4096 };
static const unsigned long mapping_bytes = 16UL << 30;

static void check(int ok, const char *what){
    if(!ok){
        printf("EXP_A FAIL %s\n", what);
        _exit(1);
    }
}

/* Deterministic distinct pages spanning the entire reservation, including
 * its first and last pages. Neither setup nor measurement touches the gaps. */
static unsigned long byte_offset(unsigned long i, unsigned long touched){
    return (i * (mapping_bytes / page_size - 1) / (touched - 1)) * page_size;
}

static long measure(enum memory_metric kind, const volatile char *mapping){
    long n = exp_memory(kind, (unsigned long)mapping, mapping_bytes);
    check(n >= 0, "query VMA");
    return n;
}

static void measure_child(volatile char *mapping, unsigned long touched, long before,
                          long resident, int *done){
    const unsigned long checkpoints[] = {0, touched / 10, touched / 2, touched};
    long cow_start = measure(COW_ALLOCATIONS, mapping);
    unsigned long modified = 0;
    for(unsigned int i = 0; i < sizeof(checkpoints) / sizeof(checkpoints[0]); i++){
        while(modified < checkpoints[i]){
            unsigned long offset = byte_offset(modified, touched);
            check(mapping[offset] == 1, "child inherited parent data");
            mapping[offset] = 2;
            mapping[offset] = 3;
            check(mapping[offset] == 3, "private write");
            modified++;
        }
        long cows = measure(COW_ALLOCATIONS, mapping) - cow_start;
        long child_pages = measure(RESIDENT_PAGES, mapping);
        long shared = measure(SHARED_FRAMES, mapping);
        check(cows == (long)modified && child_pages == resident &&
              shared == resident - (long)modified, "COW/leaf/reference counts");
        printf("EXP_A virtual_bytes=%D touched=%D before=%D resident=%D modified=%D "
               "child_resident=%D child_shared=%D cow_pages=%D\n",
               (long)mapping_bytes, (long)touched, before, resident, (long)modified,
               child_pages, shared, cows);
    }
    check(!munmap((void *)mapping, mapping_bytes), "child release");
    __atomic_store_n(done, 1, __ATOMIC_RELEASE);
    _exit(0);
}

int main(void){
    const unsigned long trials[] = {100, 1000, 10000};
    int *done = mmap(0, page_size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check(done != MAP_FAILED, "shared completion");
    for(unsigned int i = 0; i < sizeof(trials) / sizeof(trials[0]); i++){
        unsigned long touched = trials[i];
        __atomic_store_n(done, 0, __ATOMIC_RELAXED);
        volatile char *mapping = mmap(0, mapping_bytes, PROT_READ | PROT_WRITE,
                                      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        check((void *)mapping != MAP_FAILED, "reserve 16 GiB");
        long before = measure(RESIDENT_PAGES, mapping);
        check(!before, "untouched reservation");
        for(unsigned long j = 0; j < touched; j++)
            mapping[byte_offset(j, touched)] = 1;
        long resident = measure(RESIDENT_PAGES, mapping);
        check(resident == (long)touched, "resident leaves after touches");
        int child = fork();
        check(child >= 0, "fork");
        if(!child) measure_child(mapping, touched, before, resident, done);
        while(!__atomic_load_n(done, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
        for(unsigned long j = 0; j < touched; j++)
            check(mapping[byte_offset(j, touched)] == 1, "parent isolation");
        check(!munmap((void *)mapping, mapping_bytes), "parent release");
    }
    check(!munmap(done, page_size), "completion release");
    putstring("EXP_A PASS\n");
    _exit(0);
}
