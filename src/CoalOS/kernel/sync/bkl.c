#include <kernel/sync/bkl.h>
#include <kernel/core/log.h>
#include <kernel/lib/assert.h>
#include <kernel/cpu/ipi.h>
#include <kernel/cpu/syscall_fast.h>
#include <kernel/debug/lockdep.h>
#include <kernel/drivers/timer/lapic.h>

uint32_t g_ncpus = 1;
uint64_t g_bkl_wait_rounds_max;

/* Statistics (/proc/bklstat), in TSC ticks, kept per CPU by the CPU itself while it holds the lock or waits for it. */
struct bkl_stat { uint64_t held, wait, acquires, since; } g_bkl_stat[MAX_CPUS];
static uint64_t g_bkl_t0;

static inline uint64_t tsc(void) {
    uint32_t lo, hi;

    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void bkl_stat_get(struct bkl_totals *t) {
    t->held = t->wait = t->acquires = 0;
    for (unsigned i = 0; i < MAX_CPUS; i++) { t->held += g_bkl_stat[i].held; t->wait += g_bkl_stat[i].wait; t->acquires += g_bkl_stat[i].acquires; }
    t->wall = g_bkl_t0 ? tsc() - g_bkl_t0 : 0;
}

/* Ticket lock: `next` is taken with an atomic add, `serving` is only written by the owner. */
volatile uint32_t g_bkl_next, g_bkl_serving;

#ifdef COAL_DEBUG_KERNEL
/* The serving value bkl_unlock last published. Every hand-over must go through bkl_unlock, which kicks a halted waiter: an
 * assembly object built with an old BKL_RELEASE (an inline `inc serving`) once left the next CPU halted forever. */
static volatile uint32_t g_bkl_handed;
#endif

/* The ticket the boot CPU takes when the others start: 0, or close to the wrap with coal.bkl_wrap= (smp.c), so that a test
 * crosses 0xFFFFFFFF -> 0 soon after boot. */
uint32_t g_bkl_first_ticket;

/* The boot CPU holds the lock without a ticket while it is alone. When the others start it takes the first ticket for it. */
void bkl_go_smp(uint32_t ncpus) {
    this_cpu()->bkl_held = 2;
    g_bkl_stat[this_cpu()->id].since = g_bkl_t0 = tsc();
    g_bkl_next = g_bkl_first_ticket + 1;
    g_bkl_serving = g_bkl_first_ticket;
    g_syscall_smp = 1;                          /* the system call entry no longer takes the lock with a plain store */
    __atomic_store_n(&g_ncpus, ncpus, __ATOMIC_RELEASE);
}

void bkl_init_boot(void) {
    this_cpu()->bkl_held = 1;
}

/* A waiter that has spun this long halts until its ticket comes up (the releaser sends IPI_KICK), so that it gives its host CPU
 * back when the guest has more CPUs than the host has cores (4 vCPUs on 2 host cores: spinners kept the holder and the CPUs that
 * owe it a TLB flush off the host). Halting needs interrupts on: the task priority holds back every vector below the IPIs, so
 * only IPIs (which never take the lock) and the spurious vector (ignored) can arrive. The boot CPU also gets the PIC's
 * interrupts through ExtINT, which the task priority does not hold back: it masks their way in. Only once the CPU takes IPIs.
 * The boot CPU used to spin for as long as it waited. With fewer host cores than CPUs the host then ran it last: it got 26 turns with
 * the lock a second while the others, which halted, got 860 each, and a thread on it was that much slower. */
/* 100 (not 2000): thr_torture with 8 threads at 4 CPUs on 2 host cores 29.7 s -> 5.8 s, the holder keeps its host core; 2 CPUs about the same. */
#define BKL_SPIN_BEFORE_HALT 100
#define TPR_IPIS_ONLY        0xE0           /* class 0xE: vectors 0x00-0xEF held back, the IPIs (0xF0-0xF3) pass */

/* The ticket a halted CPU waits for, with BKL_HALTED set; 0: not halted. The flag is outside the 32 ticket bits, so every ticket,
 * 0xFFFFFFFF included, is told apart from "not halted". */
#define BKL_HALTED (1ull << 32)
static volatile uint64_t g_bkl_sleeper[MAX_CPUS];
uint64_t g_bkl_halts;                                /* waits that halted (/proc/bklstat), summed loosely */

static void bkl_wait(struct percpu *cpu, uint32_t my) {
    uint32_t spins = 0;
    bool may_halt = __atomic_load_n(&g_ipi_mask, __ATOMIC_ACQUIRE) & (1u << cpu->id);

    while (__atomic_load_n(&g_bkl_serving, __ATOMIC_ACQUIRE) != my) {
        ipi_poll();                     /* the holder may be waiting for our TLB flush */
        if (!may_halt || ++spins < BKL_SPIN_BEFORE_HALT) {
            asm volatile("pause" ::: "memory");
            continue;
        }
        if (cpu->id == 0) lapic_pic_hold(true);      /* before the priority: QEMU takes back an interrupt already on its way to the CPU then */
        lapic_set_tpr(TPR_IPIS_ONLY);
        __atomic_store_n(&g_bkl_sleeper[cpu->id], BKL_HALTED | my, __ATOMIC_SEQ_CST);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);            /* against bkl_unlock: store serving, fence, load sleeper */
        if (__atomic_load_n(&g_bkl_serving, __ATOMIC_ACQUIRE) != my) {
            __atomic_fetch_add(&g_bkl_halts, 1, __ATOMIC_RELAXED);
            asm volatile("sti; hlt; cli" ::: "memory");    /* a kick sent before the sti is pending and ends the hlt at once */
        }
        __atomic_store_n(&g_bkl_sleeper[cpu->id], 0, __ATOMIC_RELAXED);
        if (cpu->id == 0) lapic_pic_hold(false);
        lapic_set_tpr(0);
    }
}

void bkl_lock(void) {
    struct percpu *cpu = this_cpu();

    if (g_ncpus > 1) {
        __atomic_store_n(&cpu->bkl_waiting, 1, __ATOMIC_SEQ_CST);     /* before the ticket: see tlb_targets() */
        uint32_t my = __atomic_fetch_add(&g_bkl_next, 1, __ATOMIC_RELAXED);
        uint64_t t0 = tsc(), r0 = __atomic_load_n(&g_pp_rounds, __ATOMIC_ACQUIRE);

        bkl_wait(cpu, my);
        uint64_t waited = __atomic_load_n(&g_pp_rounds, __ATOMIC_ACQUIRE) - r0;

        if (waited > g_bkl_wait_rounds_max) g_bkl_wait_rounds_max = waited;     /* under the lock now */
#ifdef COAL_DEBUG_KERNEL
        if (__atomic_load_n(&g_bkl_handed, __ATOMIC_ACQUIRE) != my) {
            KLOG_ERROR("bkl", "cpu %u got ticket %u, but bkl_unlock last handed over %u: released without bkl_unlock (no kick)",
                       (unsigned)cpu->id, my, (unsigned)g_bkl_handed);
            KERNEL_PANIC_HALT("big kernel lock released behind bkl_unlock's back");
        }
#endif
        if (cpu->tlb_stale) {                   /* a holder changed mappings of our address space while we waited: drop them all */
            cpu->tlb_stale = 0;
            asm volatile("mov %%cr3, %%rax\n\tmov %%rax, %%cr3" ::: "rax", "memory");
        }
        __atomic_store_n(&cpu->bkl_waiting, 0, __ATOMIC_RELAXED);
        cpu->bkl_held = 2;
        struct bkl_stat *st = &g_bkl_stat[cpu->id];

        st->since = tsc();
        st->wait += st->since - t0;
        st->acquires++;
    } else {
        cpu->bkl_held = 1;
    }
}

void bkl_unlock(void) {
    struct percpu *cpu = this_cpu();
    uint8_t how = cpu->bkl_held;

    if (how == 2) tlb_assert_fresh("bkl_unlock");     /* every return to user mode passes here with a ticket */
    cpu->bkl_held = 0;
    if (how == 2) g_bkl_stat[cpu->id].held += tsc() - g_bkl_stat[cpu->id].since;
    if (how == 2) {
        uint32_t next = g_bkl_serving + 1;

#ifdef COAL_DEBUG_KERNEL
        __atomic_store_n(&g_bkl_handed, next, __ATOMIC_RELAXED);      /* published by the release store of serving */
#endif
        __atomic_store_n(&g_bkl_serving, next, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);            /* against bkl_wait: store sleeper, fence, load serving */
        for (uint32_t i = 0; i < MAX_CPUS; i++)
            if (__atomic_load_n(&g_bkl_sleeper[i], __ATOMIC_RELAXED) == (BKL_HALTED | next)) { lapic_send_ipi(g_cpus[i].apic_id, IPI_KICK); break; }
    }
}

void bkl_relax(void) {
    if (this_cpu()->bkl_held != 2) return;          /* one CPU: nobody to let in */
    if (__atomic_load_n(&g_bkl_next, __ATOMIC_ACQUIRE) == g_bkl_serving + 1) return;     /* no ticket taken after ours */
    unsigned depth = lockdep_bkl_release();

    bkl_unlock();
    bkl_lock();
    lockdep_bkl_reacquire(depth);
}

#ifdef COAL_DEBUG_KERNEL
void bkl_assert_failed(const char *what, const void *caller) {
    KLOG_ERROR("bkl", "not held in %s (cpu %u, caller %p)", what, (unsigned)this_cpu()->id, caller);
    KERNEL_PANIC_HALT("big kernel lock not held");
}
#endif
