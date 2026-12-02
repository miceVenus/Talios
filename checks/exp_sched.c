#include "../user/mman.h"
#include "../user/stdio.h"
#include "../user/unistd.h"
#include "exp_sched.h"
#include <cpuid.h>

__asm__(".pushsection .text.entry,\"ax\"\n jmp main\n .popsection");

enum { workers = 16, page = 4096, steps_per_round = 1024 };

struct task_result {
    int ready, done;
    long pid, priority;
    unsigned long rounds, cpu_mask;
} __attribute__((aligned(64)));

struct workload {
    unsigned long start, duration;
    struct task_result task[workers];
};

static void check(int ok, char *what){
    if(!ok){
        printf("EXP_B FAIL %s\n", what);
        _exit(1);
    }
}

static unsigned long compute_round(unsigned long x){
    unsigned int steps = steps_per_round;
    __asm__ volatile("1: imulq $1664525, %0, %0\n\t"
                     "addq $1013904223, %0\n\t"
                     "sub $1, %1\n\tjnz 1b"
                     : "+&r"(x), "+r"(steps) :: "cc");
    return x;
}

static void worker(struct workload *w, int index){
    struct task_result *t = &w->task[index];
    t->pid = exp_sched(EXP_SCHED_PID, 0);
    t->priority = exp_sched(EXP_SCHED_PRIORITY, 0);
    __atomic_store_n(&t->ready, 1, __ATOMIC_RELEASE);
    unsigned long start;
    while(!(start = __atomic_load_n(&w->start, __ATOMIC_ACQUIRE)))
        __asm__ volatile("pause");
    unsigned long end = start + w->duration;
    unsigned long now = exp_sched(EXP_SCHED_NOW, 0);
    unsigned long x = index + 1, rounds = 0, mask = 0;
    while(now < end){
        unsigned int a, b, c, d;
        __cpuid(1, a, b, c, d);
        unsigned int id = b >> 24;
        x = compute_round(x);
        unsigned long after = exp_sched(EXP_SCHED_NOW, 0);
        if(now >= start && after <= end){
            rounds++;
            if(id < 64) mask |= 1UL << id;
        }
        now = after;
    }
    t->rounds = rounds;
    t->cpu_mask = mask;
    __atomic_store_n(&t->done, 1, __ATOMIC_RELEASE);
}

int main(void){
    struct workload *w = mmap(0, page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    check((void *)w != MAP_FAILED, "shared result page");
    int cpus = exp_sched(EXP_SCHED_CPUS, 0);
    long period = exp_sched(EXP_SCHED_PERIOD_FS, 0);
    check(cpus > 0 && cpus <= 16 && period > 0, "CPU topology and HPET");
    w->duration = EXP_SCHED_SECONDS * EXP_SCHED_FS_PER_SEC / (unsigned long)period;
    for(int i = 1; i < workers; i++){
        int pid = fork();
        check(pid >= 0, "fork");
        if(!pid){
            worker(w, i);
            _exit(0);
        }
    }
    for(int i = 1; i < workers; i++)
        while(!__atomic_load_n(&w->task[i].ready, __ATOMIC_ACQUIRE))
            __asm__ volatile("pause");
    long start = exp_sched(EXP_SCHED_ARM, 0);
    check(start > 0, "arm common window");
    __atomic_store_n(&w->start, (unsigned long)start, __ATOMIC_RELEASE);
    worker(w, 0);

    unsigned long total = 0, mask = 0, least = ~0UL, most = 0;
    for(int i = 0; i < workers; i++){
        struct task_result *t = &w->task[i];
        while(!__atomic_load_n(&t->done, __ATOMIC_ACQUIRE)) __asm__ volatile("pause");
        check(t->rounds && t->priority == w->task[0].priority, "equal priority and progress");
        printf("EXP_B kind=task index=%d pid=%D priority=%D rounds=%D mask=%D\n",
               i, t->pid, t->priority, t->rounds, t->cpu_mask);
        total += t->rounds;
        mask |= t->cpu_mask;
        if(t->rounds < least) least = t->rounds;
        if(t->rounds > most) most = t->rounds;
    }
    for(int i = 0; i < cpus; i++){
        long busy = exp_sched(EXP_SCHED_BUSY, i);
        check(busy > 0 && (unsigned long)busy <= w->duration, "bounded CPU busy ticks");
        printf("EXP_B kind=cpu index=%d busy_ticks=%D\n", i, busy);
    }
    int observed = 0;
    for(unsigned long m = mask; m; m &= m - 1) observed++;
    check(observed == cpus, "all CPUs sampled in user mode");
    printf("EXP_B kind=summary cpus=%d workers=%d window_ticks=%D period_fs=%D total_rounds=%D used_mask=%D min_rounds=%D max_rounds=%D steps_per_round=%d\n",
           cpus, workers, w->duration, period, total, mask, least, most, steps_per_round);
    putstring("EXP_B PASS\n");
    _exit(0);
}
