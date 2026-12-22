#include <kernel/sync/spinlock.h>
#include <kernel/cpu/ipi.h>
#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/lockdep.h>
#endif

/* Interrupts are off here, and the holder may be the holder of the big kernel lock as well, waiting for this CPU to flush its TLB with
 * this very spinlock held (mm->lock in munmap): serve such a request while waiting, as bkl_lock does. */
static __attribute__((noinline)) void contended(spinlock_t *lock) {
    do {
        while (__atomic_load_n(&lock->locked, __ATOMIC_RELAXED)) {
            ipi_poll();
            asm volatile("pause" ::: "memory");
        }
    } while (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE));
}

#ifdef COAL_DEBUG_KERNEL
void spinlock_init_at(spinlock_t *lock, const char *site) {
    lock->locked = 0;
    lockdep_class_init(lock, &lock->cls, site);
}
#else
void spinlock_init(spinlock_t *lock) {
    lock->locked = 0;
}
#endif

uintptr_t spinlock_acquire_irqsave(spinlock_t *lock) {
    uintptr_t flags = local_irq_save();
#ifdef COAL_DEBUG_KERNEL
    lockdep_acquire(lock, &lock->cls, (uintptr_t)__builtin_return_address(0));
#endif
    if (__builtin_expect(__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE), 0)) contended(lock);
    return flags;
}

void spinlock_release_irqrestore(spinlock_t *lock, uintptr_t flags) {
#ifdef COAL_DEBUG_KERNEL
    lockdep_release(lock, lock->cls);
#endif
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
    local_irq_restore(flags);
}

void spinlock_acquire(spinlock_t *lock) {
#ifdef COAL_DEBUG_KERNEL
    lockdep_acquire(lock, &lock->cls, (uintptr_t)__builtin_return_address(0));
#endif
    if (__builtin_expect(__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE), 0)) contended(lock);
}

void spinlock_release(spinlock_t *lock) {
#ifdef COAL_DEBUG_KERNEL
    lockdep_release(lock, lock->cls);
#endif
    __atomic_clear(&lock->locked, __ATOMIC_RELEASE);
}

bool spinlock_try_acquire(spinlock_t *lock) {
    if (__atomic_test_and_set(&lock->locked, __ATOMIC_ACQUIRE)) return false;
#ifdef COAL_DEBUG_KERNEL
    lockdep_acquired_try(lock, &lock->cls, (uintptr_t)__builtin_return_address(0));
#endif
    return true;
}

bool spinlock_try_acquire_irqsave(spinlock_t *lock, uintptr_t *flags) {
    *flags = local_irq_save();
    if (spinlock_try_acquire(lock)) return true;
    local_irq_restore(*flags);
    return false;
}
