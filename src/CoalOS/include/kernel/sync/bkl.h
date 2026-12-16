/**
 * @file bkl.h
 * @brief The big kernel lock. Design: reports/smp.md ("BKL design").
 *
 * INVARIANT: ring-0 code outside the allowlist runs with the lock held by this CPU (percpu.bkl_held). A context switch (always
 * inside schedule(), always with the lock held) completes with it held; then the task that runs next gives it to the CPUs that
 * wait for it, if any, and takes it again in ticket order (bkl_relax, as Linux 2.2 released the kernel lock of a task that
 * blocks): two tasks that wake each other inside the kernel no longer keep the other CPUs out. tcb.bkl_depth keeps the depth a
 * task had when it left the CPU (debug kernel: checked when it runs again). The lock is also taken on entry from user mode and
 * by an interrupt that finds the CPU unlocked (idle in hlt), and dropped on every return to user mode and before idle halts.
 * All these functions run with interrupts off. Design: reports/bkl_sleep.md.
 */
#ifndef KERNEL_SYNC_BKL_H
#define KERNEL_SYNC_BKL_H

#include <kernel/core/types.h>
#include <kernel/cpu/percpu.h>

extern uint32_t g_ncpus;                /* CPUs running; the ticket lock is only used when more than one */

/* One instruction: a task in the kernel holds the lock on whichever CPU it runs, so the answer is right with interrupts on too
 * (a pointer to "this CPU" kept across a task switch would test the flag of the CPU the task has left). */
static inline bool bkl_held(void) { return percpu_read(bkl_held) != 0; }

/** Takes the lock (IRQs off, not held by this CPU). Spins serving IPI requests. */
void bkl_lock(void);

/** Drops it (IRQs off, held). */
void bkl_unlock(void);

/** At the end of a task switch (IRQs off, held, no spinlock and no run queue lock held): if another CPU waits, drops the lock and
 *  takes it again behind the waiters. */
void bkl_relax(void);

/** The boot CPU, which holds the lock, switches it to ticket mode and publishes the CPU count (call with interrupts off, before the
 *  other CPUs are told to go). */
void bkl_go_smp(uint32_t ncpus);
extern uint32_t g_bkl_first_ticket;      /* the ticket bkl_go_smp starts at (coal.bkl_wrap=N: N tickets before the wrap) */
extern volatile uint32_t g_bkl_next;     /* the next ticket to be taken (/proc/bklstat) */

/** Text of /proc/bklstat: CPUs, TSC ticks since the lock went to ticket mode, ticks held and waited (summed over CPUs), acquisitions. */
struct bkl_totals { uint64_t wall, held, wait, acquires; };
void bkl_stat_get(struct bkl_totals *t);
extern uint64_t g_bkl_halts;             /* waits that halted until their ticket came up (bkl_lock) */
/* The kernel's ping-pong test hook (scheduler_pingpong_test) counts its rounds in g_pp_rounds; bkl_lock keeps the most rounds
 * that went by while one CPU waited for its ticket, since the last ping-pong started (/proc/bklstat pingpong_wait_rounds). A
 * count of hand-overs, not a time: a host that does not run a vCPU for a second changes times, not this. */
extern volatile uint64_t g_pp_rounds;
extern uint64_t g_bkl_wait_rounds_max;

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
