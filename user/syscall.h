#ifndef SYSCALL_H
#define SYSCALL_H

#define __NR_putstring  1
#define __NR_open       2
#define __NR_close      3
#define __NR_read       4
#define __NR_write      5
#define __NR_lseek      6
#define __NR_fork       7
#define __NR_vfork      8
#define __NR_execve     9
#define __NR_brk        10
#define __NR_ioctl      11
#define __NR_reboot     12
#define __NR_chdir      13
#define __NR_fchdir     14
#define __NR_getdents   15
#define __NR_mmap       16
#define __NR_munmap     17
#define __NR_msync      18
#define __NR_exit       19

#ifdef TALIOS_EXPERIMENT
#define __NR_exp_memory 20
#define __NR_exp_sched  21
#define __NR_exp_tlb    22
#endif


#endif
