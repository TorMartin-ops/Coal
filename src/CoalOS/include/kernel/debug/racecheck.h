/**
 * @file racecheck.h
 * @brief Preemption race checker (COAL_RACECHECK, a variant of the debug kernel). docs/testing/racecheck.md.
 *
 * Kernel code is switched out wherever interrupts are on: a clock event that ends the time slice calls schedule(), and the task
 * that runs next takes over the big kernel lock. Code that reads shared state, and reads or writes it again, with interrupts on
 * and no lock can therefore see the state change in between (the lost wake-up in drivers/wait.c), and a pointer to "this CPU"
 * can outlive a move to another CPU (the false "big kernel lock not held").
 *
 * The checker makes those interleavings happen and names them. The compiler calls it before every memory access
 * (-fsanitize=thread: __tsan_read8 and friends, implemented here, no runtime library). For a seeded sample of the accesses made
 * in preemptible context (interrupts on, task context) it
 *   1. remembers the address ("watch"), and
 *   2. preempts the task right there, exactly as a clock event could, in favour of any other runnable task;
 *   3. every access made by another task or by an interrupt handler while the first is switched out is compared with the
 *      watch: an overlap with at least one write is a race, reported with both code addresses and both backtraces. A value that
 *      changed without a checked access (assembly, a device) is reported too.
 * Without sampling it also reports
 *   4. kernel data (.data, .bss) that an interrupt handler touches and a task touches with interrupts on, one of them writing;
 *   5. per-CPU data of the running CPU (struct percpu, registered arrays) accessed through a pointer with interrupts on.
 * Code that runs without the big kernel lock (syscall_fast.h) runs at the same time as the lock's holder, whose interrupts may be
 * off. There the checker holds a sample of the accesses still for a moment and
 *   6. reports an access by another CPU to the same bytes meanwhile, one of the two writing ("nolock").
 * At one CPU under -icount, with no host block I/O (racecheck.py puts the root disk in RAM), a seed gives the same preemptions,
 * and the same reports, every run.
 */
#ifndef KERNEL_DEBUG_RACECHECK_H
#define KERNEL_DEBUG_RACECHECK_H

#include <kernel/core/types.h>

#ifdef COAL_RACECHECK
/** Reads coal.race=warn|panic|off (default warn), coal.raceseed=N (default: coal.seed) and coal.racemax=N. After cmdline_init. */
void racecheck_init(void);
/** Starts checking: call once, when tasks are about to run. */
void racecheck_start(void);
/** One line of counters on the console ("RACE-STAT: ..."), at power-off. */
void racecheck_summary(void);
/** An array with one element per CPU: an access to the running CPU's element with interrupts on is reported (check 5). */
void racecheck_percpu_array(const void *base, size_t elem_size, unsigned n);
/** A copy or fill done in assembly (memcpy, memset): checked like one access to the whole range. */
void racecheck_range(const void *addr, size_t size, bool write, uintptr_t pc);

/** Memory that is handed out again (a heap object, page frames): its history is dropped. */
void racecheck_forget(const void *addr, size_t size);
void racecheck_freed(const void *addr, size_t size, uintptr_t pc);
/** The running task took (+1) or dropped (-1) a mutex: what it touches while it holds one is taken to be protected by it. */
void racecheck_mutex(int delta);

/* An access that is meant to be unprotected: one aligned load of a value that may be stale, a statistics counter. The reason goes
 * in a comment at the use. Compiles to the plain expression in every other kernel. */
void racecheck_off(void);
void racecheck_on(void);
#define RACE_BENIGN(expr) ({ racecheck_off(); __typeof__(expr) rc_v_ = (expr); racecheck_on(); rc_v_; })
#define RACE_BENIGN_DO(stmt) do { racecheck_off(); stmt; racecheck_on(); } while (0)
#else
static inline void racecheck_init(void) {}
static inline void racecheck_start(void) {}
static inline void racecheck_summary(void) {}
static inline void racecheck_percpu_array(const void *base, size_t elem_size, unsigned n) { (void)base; (void)elem_size; (void)n; }
static inline void racecheck_range(const void *addr, size_t size, bool write, uintptr_t pc) { (void)addr; (void)size; (void)write; (void)pc; }
static inline void racecheck_forget(const void *addr, size_t size) { (void)addr; (void)size; }
static inline void racecheck_mutex(int delta) { (void)delta; }
static inline void racecheck_freed(const void *addr, size_t size, uintptr_t pc) { (void)addr; (void)size; (void)pc; }
static inline void racecheck_off(void) {}
static inline void racecheck_on(void) {}
#define RACE_BENIGN(expr) (expr)
#define RACE_BENIGN_DO(stmt) do { stmt; } while (0)
#endif

#endif
