#include <kernel/sync/mutex.h>
#include <kernel/sync/spinlock.h>
#include <kernel/sync/bkl.h>
#include <kernel/debug/lockdep.h>
#include <kernel/process/scheduler.h>
#include <kernel/debug/racecheck.h>

void mutex_lock(mutex_t *m) {
    might_sleep();
    BKL_ASSERT("mutex_lock");
    uintptr_t flags = local_irq_save();
    tcb_t *self = scheduler_is_ready() ? get_current_task() : NULL;
    while (m->locked) {
        if (self) self->wait_mutex = m;
        drv_wait_uninterruptible(&m->waiters);
    }
    if (self) self->wait_mutex = NULL;
    m->locked = true;
    m->owner = self;
    racecheck_mutex(1);
    local_irq_restore(flags);
}

bool mutex_trylock(mutex_t *m) {
    uintptr_t flags = local_irq_save();
    bool got = !m->locked;

    if (got) {
        m->locked = true;
        m->owner = scheduler_is_ready() ? get_current_task() : NULL;
        racecheck_mutex(1);
    }
    local_irq_restore(flags);
    return got;
}

void mutex_unlock(mutex_t *m) {
    uintptr_t flags = local_irq_save();
    m->locked = false;
    m->owner = NULL;
    racecheck_mutex(-1);
    drv_wake_queue(&m->waiters);
    local_irq_restore(flags);
}
