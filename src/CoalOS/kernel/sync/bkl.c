#include <kernel/sync/bkl.h>
#include <kernel/core/log.h>
#include <kernel/lib/assert.h>

uint32_t g_ncpus = 1;

/* Ticket lock: `next` is taken with an atomic add, `serving` is only written by the owner. */
volatile uint32_t g_bkl_next, g_bkl_serving;

void bkl_init_boot(void) {
    this_cpu()->bkl_held = 1;
}

void bkl_lock(void) {
    struct percpu *cpu = this_cpu();

    if (g_ncpus > 1) {
        uint32_t my = __atomic_fetch_add(&g_bkl_next, 1, __ATOMIC_RELAXED);

        while (__atomic_load_n(&g_bkl_serving, __ATOMIC_ACQUIRE) != my)
            asm volatile("pause" ::: "memory");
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
