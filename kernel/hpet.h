#ifndef HPET_H
#define HPET_H

void hpet_init();

void hpet_delay_us(unsigned long us);

#ifdef TALIOS_EXPERIMENT
#include "memory.h"

static inline unsigned long exp_hpet_now(void){
    return *(volatile unsigned long *)PHY_TO_VIRT(0xfed000f0UL);
}

static inline unsigned long exp_hpet_period_fs(void){
    return *(volatile unsigned long *)PHY_TO_VIRT(0xfed00000UL) >> 32;
}
#endif
#endif
