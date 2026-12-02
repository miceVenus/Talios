#include "exp_tlb.h"
#include "../user/fcntl.h"
#include "../user/mman.h"
#include "../user/stdio.h"
#include "../user/unistd.h"
#include <cpuid.h>

__asm__(".pushsection .text.entry,\"ax\"\n jmp main\n .popsection");

enum { page_size = 4096, max_cpus = 16, samples = 32 };
enum command { WARM_WRITE, PROBE_WRITE, FIRST_READER, READ_FILE, STOP };
static volatile unsigned char *perm_page, *file_page;
static unsigned int epoch, finished[max_cpus], worker_cpu[max_cpus];
static int command, writer, marker, cpu_count;
static struct exp_tlb_sample results[2][samples];

static void require(int ok, const char *reason){
    if(!ok){
        printf("EXP_C FAIL %s\n", reason);
        _exit(1);
    }
}

static unsigned int apic_id(void){
    unsigned int a, b, c, d;
    __cpuid(1, a, b, c, d);
    return b >> 24;    /* flat Bochs topology used by the harness */
}

static void worker(unsigned long id){
    unsigned int last = 0;
    for(;;){
        unsigned int next;
        while((next = __atomic_load_n(&epoch, __ATOMIC_ACQUIRE)) == last)
            __asm__ volatile("pause");
        last = next;
        int op = command;
        if(op == WARM_WRITE) perm_page[id] = 0;
        if(op == PROBE_WRITE && (int)id == writer) perm_page[id] = (unsigned char)marker;
        if(op == READ_FILE || (op == FIRST_READER && (int)id == writer))
            require(file_page[0] == marker, "remapped byte on remote CPU");
        worker_cpu[id] = apic_id();
        __atomic_store_n(&finished[id], next, __ATOMIC_RELEASE);
        if(op == STOP) _exit(0);
    }
}

/* Each reader completes its access before releasing the next phase. No
 * thread touches the virtual address during unmap or remapping. */
static unsigned long phase(int op, int expected){
    command = op;
    marker = expected;
    unsigned int next = __atomic_add_fetch(&epoch, 1, __ATOMIC_RELEASE);
    unsigned long mask = 0;
    for(int id = 1; id < cpu_count; id++){
        while(__atomic_load_n(&finished[id], __ATOMIC_ACQUIRE) != next)
            __asm__ volatile("pause");
        require(worker_cpu[id] < (unsigned int)cpu_count, "APIC ID");
        mask |= 1UL << worker_cpu[id];
    }
    return mask;
}

static void check_delivery(struct exp_tlb_sample *s, unsigned long warm_mask){
    unsigned long peers = cpu_count - 1;
    if(s->ipis != peers || s->acks != peers || s->invlpg != peers ||
       s->sent_mask != warm_mask || s->ack_mask != warm_mask || s->active_mask != warm_mask){
        printf("EXP_C FAIL fanout warm=%D sentmask=%D ackmask=%D active=%D ipis=%D acks=%D invlpg=%D\n",
               warm_mask, s->sent_mask, s->ack_mask, s->active_mask, s->ipis, s->acks, s->invlpg);
        _exit(1);
    }
    require(s->shoot_ticks && s->op_ticks >= s->shoot_ticks, "HPET timings");
}

int main(void){
    int cfg = open("/CPUS.DAT", O_RONLY);
    unsigned char n;
    require(cfg >= 0 && read(cfg, &n, 1) == 1 && !close(cfg) && n >= 2 && n <= max_cpus, "CPUs");
    cpu_count = n;
    int fd = open("/VMCHECK.DAT", O_RONLY);
    require(fd >= 0, "open file");

    /* Keep both source frames resident and distinct, and keep an adjacent
     * PTE present so unmapping one leaf never frees its parent page table. */
    file_page = (void *)0x24000000UL;
    volatile unsigned char *pins = mmap((void *)(file_page + page_size), 2 * page_size, PROT_READ,
                                        MAP_SHARED | MAP_FIXED, fd, 0);
    require(pins == file_page + page_size && pins[0] == 1 && pins[page_size] == 2, "pin file pages");
    require(mmap((void *)file_page, page_size, PROT_READ, MAP_SHARED | MAP_FIXED, fd, 0) ==
            (void *)file_page && file_page[0] == 1, "initial mapping");
    perm_page = mmap(0, page_size, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_SHARED, -1, 0);
    require((void *)perm_page != MAP_FAILED, "write test page");
    perm_page[0] = 0;

    for(int id = 1; id < cpu_count; id++){
        unsigned long bytes = 4 * page_size;
        unsigned char *stack = mmap(0, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        require(stack != MAP_FAILED, "worker stack");
        for(unsigned long off = 0; off < bytes; off += page_size) stack[off] = 0;
        require(exp_tlb(TLB_WORKER, (unsigned long)worker, (unsigned long)(stack + bytes), id) > 0,
                "spawn CLONE_VM worker");
    }

    for(int i = 0; i < samples; i++){
        unsigned long warm = phase(WARM_WRITE, 0);
        writer = 1 + i % (cpu_count - 1);
        require(!exp_tlb(TLB_REVOKE_WRITE, (unsigned long)perm_page, 0, 0), "revoke write");
        phase(PROBE_WRITE, i + 1);
        require(perm_page[writer] == i + 1, "remote write");
        struct exp_tlb_sample *s = &results[0][i];
        require(!exp_tlb(TLB_RESULT, (unsigned long)s, 0, 0), "snapshot protect");
        check_delivery(s, warm);
        require(s->faults == 1 && s->fault_mask == (1UL << worker_cpu[writer]) &&
                (s->fault_mask & s->active_mask), "hardware write fault on invalidated CPU");
    }
    int offset = 0;
    for(int i = 0; i < samples; i++){
        unsigned long warm = phase(READ_FILE, 1 + offset);
        require(!exp_tlb(TLB_UNMAP, (unsigned long)file_page, 0, 0), "unmap");
        offset ^= 1;
        require(mmap((void *)file_page, page_size, PROT_READ, MAP_SHARED | MAP_FIXED, fd,
                     offset * page_size) == (void *)file_page, "remap alternate page");
        /* Have a single remote reader fault in the replacement before the
         * rest verify it. Simultaneous faults would sleep on the VM mutex
         * and migrate readers away from the very CPUs we just warmed. */
        writer = 1 + i % (cpu_count - 1);
        phase(FIRST_READER, 1 + offset);
        unsigned long probed = phase(READ_FILE, 1 + offset);
        require(probed == warm, "remote reader CPU mask");
        struct exp_tlb_sample *s = &results[1][i];
        require(!exp_tlb(TLB_RESULT, (unsigned long)s, 0, 0), "snapshot unmap");
        check_delivery(s, warm);
        require(s->faults == 1 && s->fault_mask == (1UL << worker_cpu[writer]) &&
                (s->fault_mask & s->active_mask), "hardware not-present fault after unmap");
    }
    phase(STOP, 0);
    for(int op = 0; op < 2; op++){
        for(int i = 0; i < samples; i++){
            struct exp_tlb_sample *s = &results[op][i];
            printf("EXP_C op=%s iteration=%d ipis=%D acks=%D invlpg=%D mask=%D op_ticks=%D shoot_ticks=%D period_fs=%D faults=%D fault_mask=%D checks=%d\n",
                   op ? "unmap" : "protect", i + 1, s->ipis, s->acks, s->invlpg, s->active_mask,
                   s->op_ticks, s->shoot_ticks, s->period_fs, s->faults, s->fault_mask,
                   op ? cpu_count - 1 : 1);
        }
    }
    putstring("EXP_C PASS\n");
    _exit(0);
}
