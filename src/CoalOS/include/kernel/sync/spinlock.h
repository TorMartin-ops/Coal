/**
 * @file spinlock.h
 * @brief Test-and-set spinlock with IRQ save/restore (single CPU today, SMP-ready)
 */
#ifndef SPINLOCK_H
#define SPINLOCK_H

#include <kernel/core/types.h>

typedef struct {
    volatile uint32_t locked;
#ifdef COAL_DEBUG_KERNEL
    uint16_t cls;                       /* lock class for the lock checker (debug kernel) */
#endif
} spinlock_t;

#ifdef COAL_DEBUG_KERNEL
/* The place that initialises a lock names its class for the lock checker. */
void spinlock_init_at(spinlock_t *lock, const char *site);
#define SPINLOCK_STR2(x) #x
#define SPINLOCK_STR(x)  SPINLOCK_STR2(x)
#define spinlock_init(l) spinlock_init_at((l), __FILE__ ":" SPINLOCK_STR(__LINE__))
#else
void spinlock_init(spinlock_t *lock);
#endif

/** Disables interrupts, takes the lock, returns the previous RFLAGS. */
uintptr_t spinlock_acquire_irqsave(spinlock_t *lock);

/** Drops the lock and restores the RFLAGS returned by acquire. */
void spinlock_release_irqrestore(spinlock_t *lock, uintptr_t flags);

/** Takes and drops the lock without touching the interrupt flag (the caller has interrupts off already). */
void spinlock_acquire(spinlock_t *lock);
/** Takes the lock if it is free; never waits, so it may be tried with any other lock held. Interrupts are off already. */
bool spinlock_try_acquire(spinlock_t *lock);
/** The same from any context: on success *flags is for spinlock_release_irqrestore(), else interrupts are as they were. */
bool spinlock_try_acquire_irqsave(spinlock_t *lock, uintptr_t *flags);
void spinlock_release(spinlock_t *lock);

#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/schedlat.h>
#endif

static inline __attribute__((always_inline)) uintptr_t local_irq_save(void) {
    uintptr_t flags;
    asm volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(flags) : : "memory");
#ifdef COAL_DEBUG_KERNEL
    if ((flags & 0x200) && g_schedlat_on) {     /* a stretch with interrupts off begins here */
        uintptr_t ip, fp;

        asm volatile("lea (%%rip), %0\n\tmov %%rbp, %1" : "=r"(ip), "=r"(fp));
        schedlat_irqs_off(ip, fp);
    }
#endif
    return flags;
}

static inline __attribute__((always_inline)) void local_irq_restore(uintptr_t flags) {
#ifdef COAL_DEBUG_KERNEL
    if ((flags & 0x200) && g_schedlat_on) schedlat_irqs_on();
#endif
    asm volatile("pushq %0\n\tpopfq" : : "r"(flags) : "memory", "cc");
}

#endif
