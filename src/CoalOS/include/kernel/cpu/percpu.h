/**
 * @file percpu.h
 * @brief Per-CPU data, reached through the GS segment base in kernel mode.
 *
 * Entries from user mode execute swapgs first (user GS base <-> IA32_KERNEL_GS_BASE), so %gs:0 always
 * holds a pointer to this structure while in the kernel. Only the boot CPU exists today; everything a
 * second CPU needs of its own (stack pointers, TSS, GDT, current task) already lives here.
 */
#ifndef PERCPU_H
#define PERCPU_H

#include <kernel/core/types.h>
#include <kernel/cpu/tss.h>
#include <kernel/debug/lockdep.h>

struct tcb;
struct pcb;

#define IST_STACK_SIZE 4096
#define MAX_CPUS 16

struct percpu {
    struct percpu *self;            /* %gs:0 */
    uint64_t kernel_rsp;            /* top of the running task's kernel stack: SYSCALL loads it */
    uint64_t user_rsp;              /* scratch: the user stack pointer during the SYSCALL entry */
    struct tcb *current;            /* the task on this CPU */
    uint32_t id;
    uint8_t bkl_held;               /* 0, 1: this CPU holds the big kernel lock (no ticket taken: one CPU), 2: with a ticket (see bkl.h) */
    volatile uint8_t need_resched;  /* a better task is runnable here: polled on the way back to user mode (syscall.asm) */
    struct pcb *fpu_owner;          /* the process whose FPU state is in this CPU's registers (fpu.c) */
    uint64_t armed_ns;              /* when this CPU's clock event device fires next, 0: not armed (timer.c) */
    volatile uint32_t online;       /* the CPU has finished ap_main (set by the CPU itself) */
    uint32_t apic_id;
    uint64_t user_fs, user_gs;      /* the user FS base and GS base the CPU holds (GS: in KERNEL_GS_BASE) */
    uint64_t gdt[9];
    struct tss tss;
    uint8_t ist_stacks[3][IST_STACK_SIZE] __attribute__((aligned(16)));
    volatile uint64_t cr3;          /* the page directory this CPU has loaded (cpu_load_cr3): who a TLB shootdown for an address space must reach */
    volatile uint8_t bkl_waiting;   /* in bkl_lock: touches no user mapping until it holds the lock (a shootdown may mark it instead, ipi.c) */
    volatile uint8_t tlb_stale;     /* marked by a shootdown while waiting: flushes all its user entries once it holds the lock */
    volatile uint32_t in_nmi;       /* in the NMI handler: runs beside the big kernel lock's holder, whatever this CPU interrupted */
    uint8_t fast;                   /* in a system call without the big kernel lock (syscall_fast.h): a fault on user memory is not resolved */
    uint64_t fast_done, fast_back;  /* such calls that finished, and that went back for the lock (/proc/bklstat) */
#ifdef COAL_DEBUG_KERNEL
    struct lockdep_state lockdep;   /* the lock checker's state of what runs here (lockdep.c) */
#endif
#ifdef COAL_RACECHECK
    uint8_t rc_switching;           /* inside schedule() with the run queue locked: the race checker only compares with its watch */
#endif
};

_Static_assert(offsetof(struct percpu, bkl_held) == 36 && offsetof(struct percpu, need_resched) == 37, "update PC_BKL_HELD, PC_NEED_RESCHED in cpu_defs.inc");
_Static_assert(offsetof(struct percpu, kernel_rsp) == 8 && offsetof(struct percpu, user_rsp) == 16 &&
               offsetof(struct percpu, current) == 24, "update PC_* in cpu_defs.inc and cpu_current()");

extern struct percpu g_cpus[MAX_CPUS];

/** Prepares CPU `idx` (ap_main, on its own stack, with the kernel page tables loaded): GDT, TSS, GS base, CR0/CR4/EFER as the boot CPU has them, syscall MSRs. */
void cpu_init_ap(uint32_t idx);

/** Records the boot CPU's control registers for the others; call when its setup is complete. */
void cpu_save_boot_state(void);

/** Sets up the boot CPU: GDT, TSS, GS base, CR4 features, and the SYSCALL MSRs. Call once, first. */
void cpu_init_boot(void);

/* The CPU this code runs on NOW. A task with interrupts on can be switched out between any two instructions (a clock event calls
 * schedule()) and resume on another CPU, so the pointer, and whatever is read through it, is only good while interrupts stay
 * off (or in the idle task, which never moves). With interrupts on read or write one value with percpu_read()/percpu_write():
 * one instruction, so it is the value of the CPU the task is on at that instant.
 * The load is volatile: without it the compiler treats it as a constant of the function and moves it across calls. mutex_lock
 * loaded it before might_sleep() and tested bkl_held through it afterwards; a task preempted in between and resumed elsewhere
 * tested the flag of the CPU it had left ("big kernel lock not held", debug kernel, 4 CPUs, fork). */
static inline struct percpu *this_cpu(void) {
    struct percpu *cpu;
    asm volatile("movq %%gs:0, %0" : "=r"(cpu));
    return cpu;
}

/* One field of the running CPU's percpu in a single %gs-relative instruction: exact with interrupts on too. Scalar fields of 1, 2, 4
 * or 8 bytes (the register operand gives the instruction its size). */
#define percpu_read(field) ({                                                                               \
    __typeof__(((struct percpu *)0)->field) v_;                                                             \
    _Static_assert(sizeof(v_) == 1 || sizeof(v_) == 2 || sizeof(v_) == 4 || sizeof(v_) == 8, "percpu_read: a scalar field"); \
    asm volatile("mov %%gs:%c1, %0" : "=r"(v_) : "i"(offsetof(struct percpu, field)));                     \
    v_; })
#define percpu_write(field, value) do {                                                                     \
    __typeof__(((struct percpu *)0)->field) v_ = (value);                                                   \
    _Static_assert(sizeof(v_) == 1 || sizeof(v_) == 2 || sizeof(v_) == 4 || sizeof(v_) == 8, "percpu_write: a scalar field"); \
    asm volatile("mov %0, %%gs:%c1" : : "r"(v_), "i"(offsetof(struct percpu, field)) : "memory");          \
} while (0)

static inline struct tcb *cpu_current(void) {
    struct tcb *t;
    asm volatile("movq %%gs:24, %0" : "=r"(t));
    return t;
}

static inline void cpu_set_current(struct tcb *t) {
    asm volatile("movq %0, %%gs:24" : : "r"(t) : "memory");
}

/** The kernel stack the next entry from user mode uses (TSS.rsp0 and the SYSCALL stack). */
void cpu_set_kernel_stack(uint64_t top);

/** Makes fs and gs the user FS and GS bases (writes the registers that differ). */
void cpu_set_user_bases(uint64_t fs, uint64_t gs);

/** The user FS and GS bases right now; user code with FSGSBASE may have changed them. */
void cpu_get_user_bases(uint64_t *fs, uint64_t *gs);

/** CPU features the kernel turned on (CR4 bits and friends). */
extern bool g_cpu_smap, g_cpu_fsgsbase;
extern volatile bool g_percpu_ready;          /* this_cpu() works: the boot CPU's GS base is set */

/* In the NMI handler (the stall dump the test kit asks for). It runs on every CPU at once, beside the holder of the big kernel lock,
 * so it must not use state that only the lock's holder may touch (the lock checker's held list) or locks this CPU may already hold. */
static inline bool cpu_in_nmi(void) { return g_percpu_ready && percpu_read(in_nmi); }

#endif
