#include "semaphore.h"

void semaphore_init(semaphore_t *sem, unsigned long count){
    spin_lock_init(&sem->lock);
    sem->count = count;
    wait_queue_init(&sem->waiters, NULL);
}

void semaphore_acquire(semaphore_t *sem){
    unsigned long irq = spin_lock_irqsave(&sem->lock);
    if(sem->count) sem->count--;
    else sleep_on(&sem->waiters, &sem->lock);  /* release hands the permit directly to this waiter */
    spin_unlock_irqrestore(&sem->lock, irq);
}

void semaphore_release(semaphore_t *sem){
    unsigned long irq = spin_lock_irqsave(&sem->lock);
    if(ListIsEmpty(&sem->waiters.wait_list))
        sem->count++;
    else
        wake_up(&sem->waiters);
    spin_unlock_irqrestore(&sem->lock, irq);
}
