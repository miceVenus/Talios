#ifndef TALIOS_EXP_SCHED_H
#define TALIOS_EXP_SCHED_H

enum exp_sched_operation {
    EXP_SCHED_NOW,
    EXP_SCHED_PERIOD_FS,
    EXP_SCHED_ARM,
    EXP_SCHED_BUSY,
    EXP_SCHED_CPUS,
    EXP_SCHED_PID,
    EXP_SCHED_PRIORITY,
};

enum { EXP_SCHED_SECONDS = 4 };
#define EXP_SCHED_FS_PER_SEC 1000000000000000UL
long exp_sched(unsigned long op, unsigned long cpu);
#endif
