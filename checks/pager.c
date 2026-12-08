#include "fcntl.h"
#include "mman.h"
#include "stdio.h"
#include "unistd.h"
#include "kernel/errno.h"

__asm__(".pushsection .text.entry,\"ax\"\n jmp main\n .popsection");

/* Touch the whole 64 MiB guest RAM budget so the kernel must reclaim pages. */
enum { page = 4096, pages = (64 * 1024 * 1024) / page };
extern long errno;
static void check(int ok, const char *why){
    if(!ok){ printf("PAGER FAIL %s\n", why); _exit(1); }
}

static unsigned long value(unsigned int i){
    return (i + 1UL) * 0x9e3779b97f4a7c15UL;
}

/* A tiny swap extent fills while read() first touches anonymous user
 * buffers. The process must get ENOMEM and still be able to unmap/retry. */
static void exhaust_swap(int fd){
    unsigned int limit = 16384, keep = 1024;
    volatile char *mem = mmap(0, limit * page, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(mem != MAP_FAILED, "reserve overcommit");
    int rc = 0;
    unsigned int i = 0;
    for(; i < limit; i++){
        if(i % page == 0) check(lseek(fd, 0, 0) == 0, "rewind");
        rc = read(fd, (void *)(mem + i * page), 1);
        if(rc != 1) break;
        mem[i * page] = 1 + i % 97;
    }
    long error = errno;
    check(!munmap((void *)(mem + keep * page), (limit - keep) * page), "release at limit");
    check(i > keep && i < limit && rc == -1 && error == -ENOMEM, "recoverable ENOMEM");
    for(unsigned int n = 0; n < keep; n++)
        check(mem[n * page] == 1 + (int)(n % 97), "content at swap limit");
    check(!munmap((void *)mem, keep * page), "release swap slots");
    putstring("PAGER LIMIT PASS\n");
    _exit(0);
}

int main(void){
    int fd = open("/VMCHECK.DAT", O_RDWR);
    check(fd >= 0, "open");
    unsigned char size;
    int config = open("/PAGER.CFG", O_RONLY);
    check(config >= 0 && read(config, &size, 1) == 1 && !close(config), "swap configuration");
    if(size == 1) exhaust_swap(fd);
    volatile char *p = mmap(0, page, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile char *q = mmap(0, page, PROT_READ, MAP_SHARED, fd, 0);
    volatile char *c = mmap(0, page, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    volatile int *shared = mmap(0, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    volatile unsigned long *mem = mmap(0, pages * page, PROT_READ | PROT_WRITE,
                                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    check(p != MAP_FAILED && q != MAP_FAILED && c != MAP_FAILED && shared != MAP_FAILED &&
          mem != MAP_FAILED, "mapping");
    shared[0] = 187;
    p[0] = 71;
    p[page - 1] = 'Z';
    c[0] = 42;
    check(q[0] == 71, "shared alias before reclaim");
    int sync_result = msync((void *)q, page, MS_SYNC);
    long sync_error = errno;
    if(sync_result != -1 || sync_error != -EIO){
        printf("PAGER FAIL first msync returned %d, errno %d\n", sync_result, (int)sync_error);
        _exit(1);
    }
    check(q[page - 1] == 'Z', "failed file writeback preserves dirty data");
    for(unsigned int i = 0; i < pages; i++){
        unsigned int at = i * (page / sizeof(*mem));
        if(i % 67 == 0){
            check(lseek(fd, 0, 0) == 0 && read(fd, (void *)&mem[at], 1) == 1 &&
                  *(volatile unsigned char *)&mem[at] == 71, "read into a demand-paged buffer");
        }
        mem[at] = value(i);
        mem[at + page / sizeof(*mem) - 1] = ~value(i);
    }
    int pid = fork();
    check(pid >= 0, "fork with swap PTEs");
    if(!pid){
        check(shared[0] == 187 && c[0] == 42 && q[0] == 71 && q[page - 1] == 'Z',
              "refault in child");
        for(unsigned int i = 0; i < pages; i += 61){
            unsigned int at = i * (page / sizeof(*mem));
            check(mem[at] == value(i), "child swapin");
            mem[at] = 13;
        }
        check(!munmap((void *)mem, pages * page), "drop child slot references");
        p[0] = 72;
        __atomic_store_n(&shared[0], 203, __ATOMIC_RELEASE);
        _exit(0);
    }
    unsigned int probe = 0;
    while(__atomic_load_n(&shared[0], __ATOMIC_ACQUIRE) != 203){
        check(mem[probe * (page / sizeof(*mem))] == value(probe), "concurrent parent refault");
        probe = (probe + 127) % pages;
    }
    check(q[0] == 72 && c[0] == 42, "shared/private after refault");
    for(unsigned int i = 0; i < pages; i++){
        unsigned int at = i * (page / sizeof(*mem));
        check(mem[at] == value(i) && mem[at + page / sizeof(*mem) - 1] == ~value(i),
              "parent COW isolation and page contents");
    }
    check(!msync((void *)p, page, MS_SYNC) && !munmap((void *)mem, pages * page), "final release");
    putstring("PAGER PASS\n");
    _exit(0);
}
