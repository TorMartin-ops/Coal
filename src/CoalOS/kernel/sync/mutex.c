#include <kernel/sync/mutex.h>
#include <kernel/sync/spinlock.h>
#include <kernel/sync/bkl.h>
#include <kernel/debug/lockdep.h>
#include <kernel/process/scheduler.h>
#include <kernel/debug/racecheck.h>

/* The wait queue and the owner belong to tasks that hold the big kernel lock (interrupts off keeps the other tasks of this CPU out).
 * The word itself is atomic: a system call without that lock takes and frees it too (mutex_fast_lock). */
static bool take(mutex_t *m, uint8_t *was) {
    *was = MUTEX_FREE;
    return __atomic_compare_exchange_n(&m->locked, was, MUTEX_TASK, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

void mutex_lock(mutex_t *m) {
    might_sleep();
    BKL_ASSERT("mutex_lock");
    uintptr_t flags = local_irq_save();
    tcb_t *self = scheduler_is_ready() ? get_current_task() : NULL;
    uint8_t was;

    while (!take(m, &was)) {
        if (was == MUTEX_FAST) {                /* on another CPU, for microseconds, and it wakes nobody: do not sleep for it */
            asm volatile("pause" ::: "memory");
            continue;
        }
        if (self) self->wait_mutex = m;
        drv_wait_uninterruptible(&m->waiters);
    }
    if (self) self->wait_mutex = NULL;
    m->owner = self;
    racecheck_mutex(1);
    local_irq_restore(flags);
}

bool mutex_trylock(mutex_t *m) {
    uintptr_t flags = local_irq_save();
    uint8_t was;
    bool got = take(m, &was);

    if (got) {
        m->owner = scheduler_is_ready() ? get_current_task() : NULL;
        racecheck_mutex(1);
    }
    local_irq_restore(flags);
    return got;
}

void mutex_unlock(mutex_t *m) {
    uintptr_t flags = local_irq_save();
    m->owner = NULL;
    __atomic_store_n(&m->locked, MUTEX_FREE, __ATOMIC_RELEASE);
    racecheck_mutex(-1);
    drv_wake_queue(&m->waiters);
    local_irq_restore(flags);
}
