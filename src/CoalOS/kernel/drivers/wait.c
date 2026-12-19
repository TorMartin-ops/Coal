#include <kernel/drivers/wait.h>
#include <kernel/process/signal.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/assert.h>
#include <kernel/core/log.h>

drv_waitq_t drv_poll_queue;

/* The lists are only touched with interrupts off (the big kernel lock keeps the other CPUs out): a clock event may switch tasks
 * wherever they are on. The debug kernel checks the callers that queue or unqueue a task. */
#ifdef COAL_DEBUG_KERNEL
static void irqs_must_be_off(const char *what) {
    uintptr_t flags;

    asm volatile("pushfq\n\tpopq %0" : "=r"(flags) : : "memory");
    if (flags & 0x200) {
        KLOG_ERROR("wait", "%s with interrupts on", what);
        KERNEL_PANIC_HALT("wait: a wait queue changed with interrupts on");
    }
}
#else
#define irqs_must_be_off(what) ((void)0)
#endif

static void enqueue(drv_waitq_t *q, tcb_t *t) {
    irqs_must_be_off("drv_wait");
    t->wait_next = q->head;
    t->wait_q = q;
    q->head = t;
}

static void dequeue(drv_waitq_t *q, tcb_t *t) {
    irqs_must_be_off("drv_wait_cancel");
    for (tcb_t **pp = &q->head; *pp; pp = &(*pp)->wait_next)
        if (*pp == t) { *pp = t->wait_next; break; }
    t->wait_next = NULL;
    t->wait_q = NULL;
}

void drv_wait_cancel(tcb_t *t) {
    if (t->wait_q) dequeue(t->wait_q, t);
}

void drv_wait_uninterruptible(drv_waitq_t *q) {
    tcb_t *self = scheduler_is_ready() ? get_current_task() : NULL;
    if (!self) {
        asm volatile("sti; hlt; cli" ::: "memory");
        return;
    }
    enqueue(q, self);
    self->state = TASK_BLOCKED;
    schedule();
    drv_wait_cancel(self);               /* woken by a signal rather than by a wake-up */
}

int drv_wait(drv_waitq_t *q) {
    if (signal_pending()) return -EINTR;
    drv_wait_uninterruptible(q);
    return signal_pending() ? -EINTR : 0;
}

int drv_wait_locked(drv_waitq_t *q, spinlock_t *lock) {
    int rc;

    if (signal_pending()) return -EINTR;
    spinlock_release(lock);
    rc = drv_wait(q);
    spinlock_acquire(lock);
    return rc;
}

int drv_wait_timeout(drv_waitq_t *q, uint32_t ms) {
    tcb_t *self = get_current_task();

    if (signal_pending()) return -EINTR;
    enqueue(q, self);
    sleep_ms(ms);                        /* a wakeup from the queue ends it early */
    drv_wait_cancel(self);               /* still queued if the timer fired */
    return signal_pending() ? -EINTR : 0;
}

/* Interrupts stay off from the first look at the queue to the last waiter: with them on, a clock event that ends the caller's
 * time slice switches tasks right here (the kernel is preemptible wherever interrupts are on), and the list is no longer what
 * was read. Between the load of the head and the store of NULL a task that put itself on the queue and blocked was erased from
 * it, its wait_q still set, and no later wake-up found it (cargo in poll() for ever, on the pipes of a rustc that had exited:
 * the waker was an execve closing a unix socket, net/unix.c wake()). During the walk a waiter that a timeout or a signal
 * woke took itself off the list the waker still followed and cut off those behind it, or was by then on another queue, which
 * the waker then broke. Callers that hold a spin lock had them off already. */
void drv_wake_queue(drv_waitq_t *q) {
    uintptr_t flags = local_irq_save();
    tcb_t *t = q->head;

    q->head = NULL;
    while (t) {
        tcb_t *next = t->wait_next;
        t->wait_next = NULL;
        t->wait_q = NULL;
        if (t->state == TASK_BLOCKED) scheduler_unblock_task(t);
        else if (t->state == TASK_SLEEPING) scheduler_wake(t);
        t = next;
    }
    local_irq_restore(flags);
}

void drv_wake_all(drv_waitq_t *q) {
    __atomic_fetch_add(&q->gen, 1, __ATOMIC_RELAXED);
    drv_wake_queue(q);
    if (q != &drv_poll_queue) drv_wake_queue(&drv_poll_queue);
}
