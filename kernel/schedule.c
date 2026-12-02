#include "schedule.h"
#include "smp.h"
#ifdef TALIOS_EXPERIMENT
#include "../checks/exp_sched.h"
#include "hpet.h"
#include "errno.h"
#endif
#ifdef TALIOS_SCHED_CHECK
#include "apic.h"
#include "printk.h"
#endif

extern union TaskUnion *InitTaskUnions[NR_CPUS];

/* The table lock protects the task registry, ready heap and running[].
 * Always take it before a task lock. No device or VM lock is acquired here. */
static struct List tasks;
static struct MinHeap ready;
static unsigned long enqueue_order;
static TaskStruct *running[NR_CPUS]; /* Idle CPUs have no entry. */
static SpinLock_T table_lock;
static long min_vrun_time, next_pid = 1;
static unsigned long idle_mask;
static long budget[NR_CPUS];

#ifdef TALIOS_EXPERIMENT
/* The table lock already serializes changes to CPU ownership. Attribute the
 * time between dispatches to the owner, clipped to one common HPET window. */
static unsigned long exp_busy_mask, exp_window_end;
static unsigned long exp_since[NR_CPUS], exp_busy_ticks[NR_CPUS];

static void exp_charge_cpu(unsigned int cpu, unsigned long now){
    unsigned long until = min(now, exp_window_end);
    if(until <= exp_since[cpu]) return;
    if(exp_busy_mask & (1UL << cpu))
        exp_busy_ticks[cpu] += until - exp_since[cpu];
    exp_since[cpu] = until;
}

static void exp_dispatch(unsigned int cpu, int busy){
    if(exp_since[cpu] < exp_window_end) exp_charge_cpu(cpu, exp_hpet_now());
    if(busy) exp_busy_mask |= 1UL << cpu;
    else exp_busy_mask &= ~(1UL << cpu);
}

long sys_exp_sched(unsigned long op, unsigned long cpu){
    switch(op){
    case EXP_SCHED_NOW:       return exp_hpet_now();
    case EXP_SCHED_PERIOD_FS: return exp_hpet_period_fs();
    case EXP_SCHED_CPUS:      return smp_cpu_count;
    case EXP_SCHED_PID:       return CURRENT->pid;
    case EXP_SCHED_PRIORITY:  return CURRENT->priority;
    case EXP_SCHED_ARM: {
        unsigned long irq = spin_lock_irqsave(&table_lock);
        if(exp_window_end){
            spin_unlock_irqrestore(&table_lock, irq);
            return -EBUSY;
        }
        unsigned long duration = EXP_SCHED_SECONDS * EXP_SCHED_FS_PER_SEC / exp_hpet_period_fs();
        unsigned long start = exp_hpet_now() + duration / 8;
        exp_window_end = start + duration;
        for(unsigned int i = 0; i < smp_cpu_count; i++) exp_since[i] = start;
        spin_unlock_irqrestore(&table_lock, irq);
        return start;
    }
    case EXP_SCHED_BUSY: {
        if(cpu >= smp_cpu_count) return -EINVAL;
        unsigned long irq = spin_lock_irqsave(&table_lock);
        if(!exp_window_end || exp_hpet_now() < exp_window_end){
            spin_unlock_irqrestore(&table_lock, irq);
            return -EAGAIN;
        }
        exp_charge_cpu(cpu, exp_window_end);
        unsigned long ticks = exp_busy_ticks[cpu];
        spin_unlock_irqrestore(&table_lock, irq);
        return ticks;
    }
    default: return -EINVAL;
    }
}
#endif

static long tick_cost(const TaskStruct *task){
    return task->priority == 2 ? 2 : 1;
}

static int ready_less(const struct MinHeapNode *left, const struct MinHeapNode *right){
    const TaskStruct *a = ContainerOf(left, const TaskStruct, ready_node);
    const TaskStruct *b = ContainerOf(right, const TaskStruct, ready_node);
    if(a->vrun_time != b->vrun_time) return a->vrun_time < b->vrun_time;
    return (long)(a->ready_order - b->ready_order) < 0;
}

static void enqueue_ready(TaskStruct *task){
    task->ready_order = enqueue_order++;
    min_heap_push(&ready, &task->ready_node);
}

static void update_min(void){
    struct MinHeapNode *first = min_heap_peek(&ready);
    long lowest = first ? ContainerOf(first, TaskStruct, ready_node)->vrun_time : __LONG_MAX__;
    for(unsigned int cpu = 0; cpu < smp_cpu_count; cpu++){
        TaskStruct *t = running[cpu];
        if(t && t->state == TASK_RUNNING)
            lowest = min(lowest, t->vrun_time);
    }
    if(lowest != __LONG_MAX__) min_vrun_time = max(min_vrun_time, lowest);
}

void scheduler_init(void){
    ListInit(&tasks);
    min_heap_init(&ready, ready_less);
}

void scheduler_tick(void){
    TaskStruct *t = CURRENT;
    int cpu = t->cpu_id;
    
    if(t == &InitTaskUnions[cpu]->task) 
        return;

    unsigned long irq = spin_lock_irqsave(&table_lock);
    raw_spin_lock(&t->lock);
    
    long cost = tick_cost(t);
    t->vrun_time += cost;
    budget[cpu] -= cost;
    if(budget[cpu] <= 0) 
        t->flags |= NEED_SCHEDULE;
    
    raw_spin_unlock(&t->lock);
    update_min();
    spin_unlock_irqrestore(&table_lock, irq);
}

/* The caller still holds the lock protecting its wait condition. A wake
 * before schedule() sees a CPU owner and restores RUNNING in place. */
void sched_prepare_sleep(void){
    TaskStruct *t = CURRENT;
    unsigned long irq = spin_lock_irqsave(&table_lock);
    raw_spin_lock(&t->lock);

    t->state = TASK_UNINTERRUPTABLE;

    raw_spin_unlock(&t->lock);
    spin_unlock_irqrestore(&table_lock, irq);
}

void wakeup_process(TaskStruct *t){
    unsigned long irq = spin_lock_irqsave(&table_lock);
    unsigned long kick = 0;
    raw_spin_lock(&t->lock);

    if(t->state == TASK_UNINTERRUPTABLE){
        t->vrun_time = max(t->vrun_time, min_vrun_time - tick_cost(t));
        t->state = t->cpu_id < 0 ? TASK_RUNNABLE : TASK_RUNNING;
        if(t->state == TASK_RUNNABLE){
            enqueue_ready(t);
            kick = idle_mask;
            CURRENT->flags |= NEED_SCHEDULE;
        }
    }

    raw_spin_unlock(&t->lock);
    raw_spin_unlock(&table_lock);

    smp_kick(kick);
    irq_restore(irq);
}

long sched_publish(TaskStruct *child){
    TaskStruct *parent = CURRENT;
    unsigned long irq = spin_lock_irqsave(&table_lock);
    
    if(child->vfork_parent){
        raw_spin_lock(&parent->lock);
        parent->state = TASK_UNINTERRUPTABLE;
        raw_spin_unlock(&parent->lock);
    }

    long pid = child->pid = next_pid++;
    
    child->cpu_id = -1;
    child->state = TASK_RUNNABLE;
    child->vrun_time = max(parent->vrun_time, min_vrun_time);
    
    ListForeAdd(&child->list, &tasks);
    enqueue_ready(child);

    unsigned long kick = idle_mask;
    int wait = child->vfork_parent != NULL;
    parent->flags |= NEED_SCHEDULE;

    raw_spin_unlock(&table_lock);
    smp_kick(kick);

    if(wait) 
        schedule();

    irq_restore(irq);
    return pid;
}

void schedule(void){
    unsigned long irq = spin_lock_irqsave(&table_lock);
    TaskStruct *prev = CURRENT;
    int cpu = prev->cpu_id;
    TaskStruct *idle = &InitTaskUnions[cpu]->task;
    idle_mask &= ~(1UL << cpu);

    raw_spin_lock(&prev->lock);

    prev->flags &= ~NEED_SCHEDULE;
    
    if(prev->state == TASK_RUNNING){
        prev->state = TASK_RUNNABLE;
        if(prev != idle) enqueue_ready(prev);
    }

    long runnable = ready.size;
    struct MinHeapNode *first = min_heap_pop(&ready);
    TaskStruct *next = first ? ContainerOf(first, TaskStruct, ready_node) : idle;
    /* A runnable prev can already be visible to another CPU. Its lock
     * prevents the new owner from claiming its stack until finish_switch. */
    if(next != prev) raw_spin_lock(&next->lock);

    next->state = TASK_RUNNING;
    next->cpu_id = cpu;
    running[cpu] = next != idle ? next : NULL;

    if(next != idle){
        long slice = max(1L, 4 / runnable);
        budget[cpu] = slice * (next->priority == 2 ? 3 : 1);
    }

    update_min();

    if(next == prev){
        raw_spin_unlock(&prev->lock);
        spin_unlock_irqrestore(&table_lock, irq);
        return;
    }

#ifdef TALIOS_EXPERIMENT
    exp_dispatch(cpu, next != idle);
#endif

    raw_spin_unlock(&next->lock);
    raw_spin_unlock(&table_lock);

    // change page table
    vm_switch_root(cpu, (unsigned long)next->lmm->pgd);
    // change context
    switch_context(prev, next, &prev->thread->rsp, &prev->thread->rip,
                   next->thread->rsp, next->thread->rip);
    
    irq_restore(irq);
}

#ifdef TALIOS_SCHED_CHECK
/* Independently record the stack each CPU actually switched onto. */
static int check_ownership(TaskStruct *task){
    static SpinLock_T lock;
    static TaskStruct *owners[NR_CPUS];
    static int reported;
    unsigned int cpu = 0, apic = get_lapic_id();
    while(cpu < smp_cpu_count && smp_apic_ids[cpu] != apic) cpu++;
    if(cpu == smp_cpu_count || task->cpu_id != (long)cpu) return -1;
    int busy = 0, result = 0;
    raw_spin_lock(&lock);
    owners[cpu] = (task->flags & PF_KTHREAD) ? NULL : task;
    for(unsigned int i = 0; i < smp_cpu_count; i++){
        if(owners[i]) busy++;
        if(i != cpu && owners[i] == task) result = -1;
    }
    if(!result && busy == (int)smp_cpu_count && !reported){
        result = busy;
        reported = 1;
    }
    raw_spin_unlock(&lock);
    return result;
}
#endif

/* Called on the incoming kernel stack, including the first dispatch of a
 * new task. Only now can another CPU use or free the outgoing stack. */
void sched_finish_switch(TaskStruct *prev){
    int dead = prev->state == TASK_DEAD;

#ifdef TALIOS_SCHED_CHECK
    int ownership = check_ownership(CURRENT);
#endif
    
    prev->cpu_id = -1;
    raw_spin_unlock(&prev->lock);
    
    if(dead) 
        kfree(prev);
#ifdef TALIOS_SCHED_CHECK
    if(ownership < 0) ColorPrintfk(RED, BLACK, "SCHED FAIL task active on two CPUs\n");
    if(ownership > 0) ColorPrintfk(BLUE, BLACK, "SCHED concurrent tasks %d\n", ownership);
#endif
}

void sched_exit(void){
    cli();
    TaskStruct *t = CURRENT;
    raw_spin_lock(&table_lock);
    raw_spin_lock(&t->lock);
    ListDelete(&t->list);
    for(struct List *p = tasks.next; p != &tasks; p = p->next){
        TaskStruct *child = ContainerOf(p, TaskStruct, list);
        if(child->parent == t) child->parent = &InitTaskUnions[0]->task;
    }
    t->state = TASK_DEAD;
    raw_spin_unlock(&t->lock);
    raw_spin_unlock(&table_lock);
    schedule();
    __builtin_unreachable();
}

void sched_idle(void){
    int cpu = CURRENT->cpu_id;
    for(;;){
        cli();
        raw_spin_lock(&table_lock);
        int has_work = min_heap_peek(&ready) != NULL;
        if(!has_work) idle_mask |= 1UL << cpu;
        raw_spin_unlock(&table_lock);
        if(has_work) schedule();
        else __asm__ volatile("sti\n\thlt\n.globl sched_idle_resume\nsched_idle_resume:" ::: "memory");
    }
}
