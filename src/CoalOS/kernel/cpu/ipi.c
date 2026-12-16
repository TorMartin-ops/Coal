#include <kernel/cpu/ipi.h>
#include <kernel/cpu/percpu.h>
#include <kernel/drivers/timer/lapic.h>
#include <kernel/sync/bkl.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/assert.h>
#include <kernel/core/log.h>

volatile uint32_t g_ipi_mask = 1;
volatile uint64_t g_ipi_tlb_requests, g_ipi_tlb_sent, g_ipi_resched_sent;     /* /proc/bklstat */
volatile uint64_t g_ipi_tlb_wait_tsc;          /* TSC ticks initiators spent waiting for flush acks (/proc/bklstat) */

static inline uint64_t rdtsc_now(void) {
    uint32_t lo, hi;

    asm volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

static volatile uintptr_t g_req_addr;
static volatile uint32_t g_req_all;
static volatile uint32_t g_req_pages = 1;      /* pages from g_req_addr to flush when not g_req_all */
static volatile uint32_t g_req_pending;         /* CPUs that still owe a flush for the current request */

static void flush_local(void) {
    if (g_req_all) {
        uint64_t cr3;

        asm volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(cr3) : : "memory");
    } else {
        for (uint32_t i = 0; i < g_req_pages; i++) asm volatile("invlpg (%0)" : : "r"(g_req_addr + (uintptr_t)i * 4096) : "memory");
    }
}

static void tlb_service(void) {
    uint32_t me = 1u << this_cpu()->id;

    if (!(__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE) & me)) return;
    flush_local();
    __atomic_fetch_and(&g_req_pending, ~me, __ATOMIC_RELEASE);
}

void ipi_dead_loop(void) {
    asm volatile("cli");
    if (!g_percpu_ready) for (;;) asm volatile("hlt");
    uint32_t me = 1u << this_cpu()->id;

    __atomic_fetch_and(&g_ipi_mask, ~me, __ATOMIC_SEQ_CST);
    for (;;) {                                  /* a shootdown that read the mask before we left it still targets us */
        if (__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE) & me) __atomic_fetch_and(&g_req_pending, ~me, __ATOMIC_RELEASE);
        asm volatile("pause" ::: "memory");
    }
}

void ipi_poll(void) {
    if (g_ncpus > 1) tlb_service();
}

void ipi_dispatch(uint32_t vector) {
    switch (vector) {
    case IPI_RESCHED:
        this_cpu()->need_resched = 1;
        break;
    case IPI_TLB:
        tlb_service();
        break;
    case IPI_KICK:                      /* only ends the hlt in bkl_lock */
        break;
    case IPI_STOP:
        lapic_eoi();
        for (;;) asm volatile("cli; hlt");
    default:
        break;
    }
    lapic_eoi();
}

void ipi_resched(uint32_t cpu) {
    __atomic_fetch_add(&g_ipi_resched_sent, 1, __ATOMIC_RELAXED);
    lapic_send_ipi(g_cpus[cpu].apic_id, IPI_RESCHED);
}

void ipi_stop_others(void) {
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (i != this_cpu()->id && (g_ipi_mask & (1u << i))) lapic_send_ipi(g_cpus[i].apic_id, IPI_STOP);
}

/* Callers run with interrupts off from choosing the targets to the last ack (paging.c): one request at a time, under the big
 * kernel lock. The debug kernel checks both, and that no earlier request is still outstanding. */
static void tlb_shoot(uint32_t others, uintptr_t vaddr, bool all, uint32_t pages) {
#ifdef COAL_DEBUG_KERNEL
    uint64_t rf;

    asm volatile("pushfq; popq %0" : "=r"(rf));
    if (rf & 0x200) KERNEL_PANIC_HALT("tlb: shootdown with interrupts on (a switch in the middle loses the request)");
    if (g_ncpus > 1 && !bkl_held()) KERNEL_PANIC_HALT("tlb: shootdown without the big kernel lock");
    if (__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE)) {
        KLOG_ERROR("tlb", "cpu %u starts a shootdown while request %#lx (%u pages) still waits for cpus %#x", (unsigned)this_cpu()->id,
                   (unsigned long)g_req_addr, g_req_pages, g_req_pending);
        KERNEL_PANIC_HALT("tlb: a second shootdown would overwrite one that is outstanding");
    }
#endif
    if (!others) return;
    g_req_addr = vaddr;
    g_req_all = all;
    g_req_pages = pages;
    g_ipi_tlb_requests++;                       /* under the BKL */
    __atomic_store_n(&g_req_pending, others, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (others & (1u << i)) { lapic_send_ipi(g_cpus[i].apic_id, IPI_TLB); g_ipi_tlb_sent++; }
    uint64_t t0 = rdtsc_now();

    while (__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE)) asm volatile("pause" ::: "memory");
    g_ipi_tlb_wait_tsc += rdtsc_now() - t0;     /* under the BKL */
}

void tlb_flush_remote(uintptr_t vaddr, bool all) {
    tlb_shoot(g_ipi_mask & ~(1u << this_cpu()->id), vaddr, all, 1);
}

void tlb_flush_remote_range(uintptr_t vaddr, uint32_t pages) {
    tlb_shoot(g_ipi_mask & ~(1u << this_cpu()->id), vaddr, false, pages);
}

void cpu_load_cr3(uint64_t cr3) {
    this_cpu()->cr3 = cr3;                      /* before the load: a shootdown that misses this CPU meanwhile is covered by the flush the load does */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    asm volatile("mov %0, %%cr3" : : "r"(cr3) : "memory");
}

/* The CPUs that may hold entries of user address space `pd` and must flush before this CPU goes on. A CPU that waits for the big kernel lock
 * (bkl_waiting), while this CPU holds it, runs no user code and touches no user mapping until it gets the lock: instead of an IPI and a
 * wait for its ack it is marked tlb_stale and flushes everything when it gets the lock (bkl_lock), which is after this CPU has released it.
 * Its flag was set before it took its ticket, so if we read 0 it is targeted and serves the IPI while it spins (ipi_poll) or halts.
 * `lazy` false: every CPU is reached (the caller is about to free a page table, which a waiting CPU's paging-structure cache may hold). */
uint64_t g_ipi_tlb_lazy;                        /* CPUs marked instead of interrupted (/proc/bklstat) */

static uint32_t cpus_with(uintptr_t pd, bool lazy) {
    uint32_t others = 0, ipis = g_ipi_mask & ~(1u << this_cpu()->id);

#ifdef COAL_DEBUG_KERNEL
    if (lazy && !bkl_held()) KERNEL_PANIC_HALT("tlb: shootdown of a user address space without the big kernel lock");
#endif
    if (!bkl_held()) lazy = false;              /* the argument above needs the lock */
    __atomic_thread_fence(__ATOMIC_SEQ_CST);    /* the page table entry was written before: a CPU that loads `pd` from here on reads the new one */
    for (uint32_t i = 0; i < MAX_CPUS; i++) {
        if (!(ipis & (1u << i)) || ((g_cpus[i].cr3 ^ pd) & ~0xFFFul)) continue;
        if (lazy && __atomic_load_n(&g_cpus[i].bkl_waiting, __ATOMIC_SEQ_CST)) {
            g_cpus[i].tlb_stale = 1;            /* published by our bkl_unlock (release), read after its bkl_wait (acquire) */
            g_ipi_tlb_lazy++;
            continue;
        }
        others |= 1u << i;
    }
    return others;
}

#ifdef COAL_DEBUG_KERNEL
void tlb_assert_fresh(const char *where) {
    /* copy_from_user and copy_to_user call this with interrupts on: one instruction per flag (percpu.h), no pointer to "this CPU"
     * that a task switch in between would leave pointing at a CPU that waits for the lock and may well be marked stale */
    if (g_ncpus > 1 && (percpu_read(tlb_stale) || !bkl_held())) {
        uintptr_t flags = local_irq_save();
        struct percpu *cpu = this_cpu();

        KLOG_ERROR("tlb", "%s on cpu %u: tlb_stale %u, big kernel lock held %u", where, (unsigned)cpu->id, (unsigned)cpu->tlb_stale,
                   (unsigned)cpu->bkl_held);
        local_irq_restore(flags);
        KERNEL_PANIC_HALT("tlb: user memory touched or user mode entered with stale TLB entries");
    }
}
#endif

void tlb_flush_remote_pd_all_cpus(uintptr_t pd) {
    tlb_shoot(cpus_with(pd, false), 0, true, 1);
}

void tlb_flush_remote_pd(uintptr_t pd, uintptr_t vaddr, bool all) {
    tlb_shoot(cpus_with(pd, true), vaddr, all, 1);
}

void tlb_flush_remote_pd_range(uintptr_t pd, uintptr_t vaddr, uint32_t pages) {
    tlb_shoot(cpus_with(pd, true), vaddr, false, pages);
}
