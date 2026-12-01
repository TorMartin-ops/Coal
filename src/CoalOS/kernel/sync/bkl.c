#include <kernel/sync/bkl.h>
#include <kernel/core/log.h>
#include <kernel/lib/assert.h>
#include <kernel/cpu/ipi.h>

uint32_t g_ncpus = 1;

/* Ticket lock: `next` is taken with an atomic add, `serving` is only written by the owner. */
volatile uint32_t g_bkl_next, g_bkl_serving;

/* The boot CPU holds the lock without a ticket while it is alone. When the others start it takes ticket 0 for it. */
void bkl_go_smp(uint32_t ncpus) {
    this_cpu()->bkl_held = 2;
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

        while (__atomic_load_n(&g_bkl_serving, __ATOMIC_ACQUIRE) != my) {
            ipi_poll();                     /* the holder may be waiting for our TLB flush */
            asm volatile("pause" ::: "memory");
        }
        cpu->bkl_held = 2;
    } else {
        cpu->bkl_held = 1;
    }
}

void bkl_unlock(void) {
    struct percpu *cpu = this_cpu();
    uint8_t how = cpu->bkl_held;

    cpu->bkl_held = 0;
    if (how == 2) __atomic_store_n(&g_bkl_serving, g_bkl_serving + 1, __ATOMIC_RELEASE);
}

#ifdef COAL_DEBUG_KERNEL
void bkl_assert_failed(const char *what, const void *caller) {
    KLOG_ERROR("bkl", "not held in %s (cpu %u, caller %p)", what, (unsigned)this_cpu()->id, caller);
    KERNEL_PANIC_HALT("big kernel lock not held");
}
#endif
