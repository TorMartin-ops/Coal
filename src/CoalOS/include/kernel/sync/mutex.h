/**
 * @file mutex.h
 * @brief Sleeping lock for code that blocks (disk I/O) while holding it.
 *
 * Waiters sleep on a wait queue instead of spinning, so a preempted holder
 * costs them nothing. Not for interrupt context. Waiting is not interruptible.
 */
#ifndef KERNEL_SYNC_MUTEX_H
#define KERNEL_SYNC_MUTEX_H

#include <kernel/drivers/wait.h>

struct tcb;

/* Who has it: nobody, a task (it may sleep, the others sleep until it is done), or a system call that runs without the big kernel
 * lock (syscall_fast.h): interrupts off, a few microseconds, never waits for anything but a spinlock. Nobody sleeps for the last. */
enum { MUTEX_FREE = 0, MUTEX_TASK = 1, MUTEX_FAST = 2 };

typedef struct {
    volatile uint8_t locked;    /* MUTEX_*, changed with atomic operations */
    struct tcb *owner;          /* for the stall dump */
    drv_waitq_t waiters;
} mutex_t;

void mutex_lock(mutex_t *m);
bool mutex_trylock(mutex_t *m);         /* takes it if it is free; never waits */
void mutex_unlock(mutex_t *m);

/** For code without the big kernel lock, interrupts off: takes the mutex if it is free, else false (go back to the lock, where one
 *  can sleep). Must be given back before interrupts are turned on. */
static inline bool mutex_fast_lock(mutex_t *m) {
    uint8_t was = MUTEX_FREE;

    return __atomic_compare_exchange_n(&m->locked, &was, MUTEX_FAST, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}
static inline void mutex_fast_unlock(mutex_t *m) { __atomic_store_n(&m->locked, MUTEX_FREE, __ATOMIC_RELEASE); }

#endif
