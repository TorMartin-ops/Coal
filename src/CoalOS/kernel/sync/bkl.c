#include <kernel/sync/bkl.h>
#include <kernel/core/log.h>
#include <kernel/lib/assert.h>
#include <kernel/cpu/ipi.h>
#include <kernel/debug/lockdep.h>

uint32_t g_ncpus = 1;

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

/* The boot CPU holds the lock without a ticket while it is alone. When the others start it takes ticket 0 for it. */
void bkl_go_smp(uint32_t ncpus) {
    this_cpu()->bkl_held = 2;
    g_bkl_stat[this_cpu()->id].since = g_bkl_t0 = tsc();
    g_bkl_next = 1;
    g_bkl_serving = 0;
    __atomic_store_n(&g_ncpus, ncpus, __ATOMIC_RELEASE);
}

void bkl_init_boot(void) {
    this_cpu()->bkl_held = 1;
}

void bkl_lock(void) {
    struct percpu *cpu = this_cpu();

    if (g_ncpus > 1) {
        uint32_t my = __atomic_fetch_add(&g_bkl_next, 1, __ATOMIC_RELAXED);
        uint64_t t0 = tsc();

        while (__atomic_load_n(&g_bkl_serving, __ATOMIC_ACQUIRE) != my) {
            ipi_poll();                     /* the holder may be waiting for our TLB flush */
            asm volatile("pause" ::: "memory");
        }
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

    cpu->bkl_held = 0;
    if (how == 2) g_bkl_stat[cpu->id].held += tsc() - g_bkl_stat[cpu->id].since;
    if (how == 2) __atomic_store_n(&g_bkl_serving, g_bkl_serving + 1, __ATOMIC_RELEASE);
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
