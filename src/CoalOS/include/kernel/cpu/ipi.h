/**
 * @file ipi.h
 * @brief Inter-processor interrupts: reschedule, TLB shootdown, stop. Handlers never take the big kernel lock.
 */
#ifndef KERNEL_CPU_IPI_H
#define KERNEL_CPU_IPI_H

#include <kernel/core/types.h>

#define IPI_VECTOR_FIRST  0xF0
#define IPI_RESCHED       0xF0      /* sets need_resched on the target */
#define IPI_TLB           0xF1      /* flush request, see tlb_flush_remote() */
#define IPI_STOP          0xF2      /* halt this CPU for good */
#define IPI_KICK          0xF3      /* wakes a CPU halted in bkl_lock (its ticket is served): nothing else to do */
#define IPI_VECTOR_LAST   0xF3

/** CPUs that take IPIs (bit per CPU index). The boot CPU is always in it. */
extern volatile uint32_t g_ipi_mask;

/** The end of a CPU that panicked: it leaves g_ipi_mask, so no new shootdown waits for it, and acknowledges forever the
 *  one that may already wait for it (the others go on, and the test kit sees the panic on the log). Interrupts off. */
void ipi_dead_loop(void) __attribute__((noreturn));

/** Counters for /proc/bklstat: TLB shootdown requests, TLB IPIs sent (one per target CPU), reschedule IPIs sent. */
extern volatile uint64_t g_ipi_tlb_requests, g_ipi_tlb_sent, g_ipi_resched_sent;
extern volatile uint64_t g_ipi_tlb_wait_tsc;

/** Loads a page directory on this CPU and records which, so that shootdowns for an address space go only to the CPUs that have it loaded
 *  (no PCID: a switch drops every non-global entry, so a CPU that left the address space holds nothing of it). Callers hold the BKL or have interrupts off. */
void cpu_load_cr3(uint64_t cr3);

/** Shootdown for the user address space with page directory `pd`: one page (or all, `all`) on the CPUs that have `pd` loaded. Waits for them. */
void tlb_flush_remote_pd(uintptr_t pd, uintptr_t vaddr, bool all);

/** The same for `pages` consecutive pages from `vaddr`: one request, one round of IPIs. */
void tlb_flush_remote_range(uintptr_t vaddr, uint32_t pages);
void tlb_flush_remote_pd_range(uintptr_t pd, uintptr_t vaddr, uint32_t pages);
/** Full flush of user address space `pd` on every other CPU that has it loaded, also those that wait for the big kernel lock (before a page
 *  table of `pd` is freed). */
void tlb_flush_remote_pd_all_cpus(uintptr_t pd);
extern uint64_t g_ipi_tlb_lazy;
/** Debug kernel: panics if this CPU is marked tlb_stale or does not hold the big kernel lock. Called where the CPU is about to touch
 *  user memory (copy_from_user, copy_to_user) or to give up the lock on its way to user mode (bkl_unlock): a CPU marked while it
 *  waited must have reloaded CR3 in bkl_lock before either. */
#ifdef COAL_DEBUG_KERNEL
void tlb_assert_fresh(const char *where);
#else
static inline void tlb_assert_fresh(const char *where) { (void)where; }
#endif

/** Handles an IPI vector on this CPU (lock-free) and acknowledges it. */
void ipi_dispatch(uint32_t vector);

/** Runs pending TLB flush requests for this CPU; called from spin loops that wait for the big kernel lock with interrupts off. */
void ipi_poll(void);

/** Wakes the CPU `cpu` (reschedule IPI). */
void ipi_resched(uint32_t cpu);

/** Stops every other CPU (panic). */
void ipi_stop_others(void);

/**
 * Flushes a page (`all` false) or the whole TLB on every other CPU and waits until they have done it. The caller holds the big
 * kernel lock and has flushed its own TLB. One request at a time (the lock serialises them). No-op on one CPU.
 */
void tlb_flush_remote(uintptr_t vaddr, bool all);

#endif
