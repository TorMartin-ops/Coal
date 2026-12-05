#include <kernel/cpu/ipi.h>
#include <kernel/cpu/percpu.h>
#include <kernel/drivers/timer/lapic.h>
#include <kernel/sync/bkl.h>

volatile uint32_t g_ipi_mask = 1;
volatile uint64_t g_ipi_tlb_requests, g_ipi_tlb_sent, g_ipi_resched_sent;     /* /proc/bklstat */

static volatile uintptr_t g_req_addr;
static volatile uint32_t g_req_all;
static volatile uint32_t g_req_pending;         /* CPUs that still owe a flush for the current request */

static void flush_local(void) {
    if (g_req_all) {
        uint64_t cr3;

        asm volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=r"(cr3) : : "memory");
    } else {
        asm volatile("invlpg (%0)" : : "r"(g_req_addr) : "memory");
    }
}

static void tlb_service(void) {
    uint32_t me = 1u << this_cpu()->id;

    if (!(__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE) & me)) return;
    flush_local();
    __atomic_fetch_and(&g_req_pending, ~me, __ATOMIC_RELEASE);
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

void tlb_flush_remote(uintptr_t vaddr, bool all) {
    uint32_t others = g_ipi_mask & ~(1u << this_cpu()->id);

    if (!others) return;
    g_req_addr = vaddr;
    g_req_all = all;
    g_ipi_tlb_requests++;                       /* under the BKL */
    __atomic_store_n(&g_req_pending, others, __ATOMIC_RELEASE);
    for (uint32_t i = 0; i < MAX_CPUS; i++)
        if (others & (1u << i)) { lapic_send_ipi(g_cpus[i].apic_id, IPI_TLB); g_ipi_tlb_sent++; }
    while (__atomic_load_n(&g_req_pending, __ATOMIC_ACQUIRE)) asm volatile("pause" ::: "memory");
}
