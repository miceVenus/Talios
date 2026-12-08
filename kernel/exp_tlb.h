#ifndef TALIOS_KERNEL_EXP_TLB_H
#define TALIOS_KERNEL_EXP_TLB_H

struct LocalMemManager;
long vm_test_revoke_write(struct LocalMemManager *mm, unsigned long addr);

int exp_tlb_tracking(unsigned long root, unsigned long addr);
void exp_tlb_sent(unsigned int cpu);
void exp_tlb_ack(unsigned int cpu, int active);
void exp_tlb_add_latency(unsigned long ticks);
void exp_tlb_fault(unsigned long addr, unsigned long error);
#endif
