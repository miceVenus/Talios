#ifndef TALIOS_EXP_TLB_H
#define TALIOS_EXP_TLB_H

enum exp_tlb_operation { TLB_WORKER, TLB_REVOKE_WRITE, TLB_UNMAP, TLB_RESULT };
struct exp_tlb_sample {
    unsigned long ipis, acks, invlpg, sent_mask, ack_mask, active_mask;
    unsigned long op_ticks, shoot_ticks, period_fs, fault_mask, faults;
};
long exp_tlb(unsigned long op, unsigned long a, unsigned long b, unsigned long c);
#endif
