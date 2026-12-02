#ifdef TALIOS_EXPERIMENT
#include "exp_tlb.h"
#include "../checks/exp_tlb.h"
#include "errno.h"
#include "hpet.h"
#include "mmap.h"
#include "sched.h"
#include "smp.h"

/* A single benchmark coordinator resets the sample while all readers are
 * behind a guest barrier. IPI handlers record events before acknowledging. */
static unsigned long watched_root, watched_va;
static int collecting, watch_fault;
static struct exp_tlb_sample sample;

int exp_tlb_tracking(unsigned long root, unsigned long addr){
    return __atomic_load_n(&collecting, __ATOMIC_ACQUIRE) &&
           root == watched_root && addr == watched_va;
}

void exp_tlb_sent(unsigned int cpu){
    sample.ipis++;
    sample.sent_mask |= 1UL << cpu;
}

void exp_tlb_ack(unsigned int cpu, int active){
    unsigned long bit = 1UL << cpu;
    __atomic_fetch_add(&sample.acks, 1, __ATOMIC_RELAXED);
    __atomic_fetch_or(&sample.ack_mask, bit, __ATOMIC_RELAXED);
    if(active){
        __atomic_fetch_add(&sample.invlpg, 1, __ATOMIC_RELAXED);
        __atomic_fetch_or(&sample.active_mask, bit, __ATOMIC_RELAXED);
    }
}

void exp_tlb_add_latency(unsigned long ticks){ sample.shoot_ticks += ticks; }

void exp_tlb_fault(unsigned long addr, unsigned long error){
    int expected = __atomic_load_n(&watch_fault, __ATOMIC_ACQUIRE);
    if(!expected || (error & 0x17) != (unsigned long)expected) return;
    if(GetCr3() == watched_root && PAGE_4K_ALIGN_DOWN(addr) == watched_va){
        __atomic_fetch_or(&sample.fault_mask, 1UL << smp_cpu_id(), __ATOMIC_RELAXED);
        __atomic_fetch_add(&sample.faults, 1, __ATOMIC_RELAXED);
    }
}

/* Launch an ordinary ring-3 task through Talios' existing CLONE_VM path,
 * with an explicit entry and a separate user stack. */
static long spawn_worker(unsigned long entry, unsigned long stack, unsigned long arg){
    if(!entry || !verify_area((void *)entry, 1) || stack < 16 ||
       (stack & 15) || !verify_area((void *)(stack - 16), 16)) return -EINVAL;
    struct PtRegs regs = {0};
    regs.r10 = regs.rdx = entry;
    regs.r11 = regs.rcx = stack - 8;
    regs.es = regs.ds = regs.ss = USER_DS;
    regs.cs = USER_CS;
    regs.rdi = arg;
    return do_fork(&regs, CLONE_VM, stack - 8, 0);
}

static long revoke_write(unsigned long addr){
    struct LocalMemManager *mm = CURRENT->lmm;
    vm_lock(mm);
    vm_area_struct *vma = find_vma(mm, addr);
    int rc = -EINVAL;
    if(vma && addr >= vma->start && (vma->mmap_flags & MAP_SHARED) &&
       (vma->mmap_flags & MAP_ANONYMOUS) && (vma->prot & PROT_WRITE)){
        struct Page *page;
        rc = vm_backing_page(vma, addr, 0, 0, &page);
        if(!rc){
            vm_writeprotect(mm, addr, page);
            page_put(page);
        }
    }
    vm_unlock(mm);
    return rc;
}

long sys_exp_tlb(unsigned long op, unsigned long a, unsigned long b, unsigned long c){
    if(op == TLB_WORKER) return spawn_worker(a, b, c);
    if(op == TLB_RESULT){
        __atomic_store_n(&watch_fault, 0, __ATOMIC_RELEASE);
        return copy_to_user(&sample, (void *)a, sizeof(sample)) ? -EFAULT : 0;
    }
    if((op != TLB_REVOKE_WRITE && op != TLB_UNMAP) || (a & (PAGE_4K_SIZE - 1)) ||
       !verify_area((void *)a, PAGE_4K_SIZE)) return -EINVAL;

    memset(&sample, 0, sizeof(sample));
    sample.period_fs = exp_hpet_period_fs();
    watched_root = (unsigned long)CURRENT->lmm->pgd;
    watched_va = a;
    __atomic_store_n(&collecting, 1, __ATOMIC_RELEASE);
    /* User protection-write #PF (7), or missing-page user read #PF (4). */
    __atomic_store_n(&watch_fault, op == TLB_REVOKE_WRITE ? 7 : 4, __ATOMIC_RELEASE);
    unsigned long begin = exp_hpet_now();
    long rc = op == TLB_UNMAP ? vm_unmap(CURRENT->lmm, a, PAGE_4K_SIZE) : revoke_write(a);
    sample.op_ticks = exp_hpet_now() - begin;
    __atomic_store_n(&collecting, 0, __ATOMIC_RELEASE);
    return rc;
}
#endif
