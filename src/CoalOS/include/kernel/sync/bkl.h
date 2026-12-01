/**
 * @file bkl.h
 * @brief The big kernel lock. Design: reports/smp.md ("BKL design").
 *
 * INVARIANT: ring-0 code outside the allowlist runs with the lock held by this CPU (percpu.bkl_held). The lock belongs to a
 * CPU, not to a task: a context switch (always inside schedule(), always with the lock held) leaves it held and the task
 * that resumes owns it. It is taken on entry from user mode and by an interrupt that finds the CPU unlocked (idle in hlt),
 * and dropped on every return to user mode and before idle halts. All three functions run with interrupts off.
 */
#ifndef KERNEL_SYNC_BKL_H
#define KERNEL_SYNC_BKL_H

#include <kernel/core/types.h>
#include <kernel/cpu/percpu.h>

extern uint32_t g_ncpus;                /* CPUs running; the ticket lock is only used when more than one */

static inline bool bkl_held(void) { return this_cpu()->bkl_held != 0; }

/** Takes the lock (IRQs off, not held by this CPU). Spins serving IPI requests. */
void bkl_lock(void);

/** Drops it (IRQs off, held). */
void bkl_unlock(void);

/** The boot CPU, which holds the lock, switches it to ticket mode and publishes the CPU count (call with interrupts off, before the
 *  other CPUs are told to go). */
void bkl_go_smp(uint32_t ncpus);

/** Text of /proc/bklstat: CPUs, TSC ticks since the lock went to ticket mode, ticks held and waited (summed over CPUs), acquisitions. */
struct bkl_totals { uint64_t wall, held, wait, acquires; };
void bkl_stat_get(struct bkl_totals *t);

/** Marks the boot CPU as the owner from the first instruction of the kernel. */
void bkl_init_boot(void);

/** Debug kernel: panics when this CPU does not hold the lock. */
#ifdef COAL_DEBUG_KERNEL
void bkl_assert_failed(const char *what, const void *caller);
#define BKL_ASSERT(what) do { if (__builtin_expect(!bkl_held(), 0)) bkl_assert_failed((what), __builtin_return_address(0)); } while (0)
#else
#define BKL_ASSERT(what) ((void)0)
#endif

#endif
