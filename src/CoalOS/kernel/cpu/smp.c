/**
 * @file smp.c
 * @brief Application processor bring-up: INIT-SIPI-SIPI with the real-mode trampoline (ap_trampoline.asm).
 *
 * `coal.smp=N` on the kernel command line starts up to N-1 more CPUs; `coal.smp=all` starts every CPU of the machine. The
 * CPUs and their local APIC ids come from the ACPI MADT (ids need not be 0..N-1 on a hypervisor); without a MADT the ids
 * are taken to be 0..N-1, as QEMU numbers them.
 */
#define LOG_MODULE "smp"
#include <kernel/cpu/smp.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/idt.h>
#include <kernel/cpu/msr.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/acpi.h>
#include <kernel/core/log.h>
#include <kernel/drivers/timer/lapic.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/memory/paging.h>
#include <kernel/lib/string.h>
#include <kernel/process/scheduler.h>
#include <kernel/sync/bkl.h>

#define AP_STACK_SIZE 16384
#define AP_WAIT_MS 500

extern const uint8_t ap_tramp_start[], ap_tramp_end[], ap_tramp_stack[], ap_tramp_cr3[], ap_tramp_index[];
extern char boot_pml4[];

volatile uint32_t g_smp_go;

static uint8_t ap_stacks[MAX_CPUS][AP_STACK_SIZE] __attribute__((aligned(16)));

/* Runs on an application processor, on its static stack, with the boot page tables: nothing here may use a lock or the heap. */
void ap_main(uint32_t idx) {
    write_cr3(g_kernel_page_directory_phys);
    g_cpus[idx].cr3 = g_kernel_page_directory_phys;
    cpu_init_ap(idx);
    idt_load();
    lapic_ap_init();
    g_cpus[idx].apic_id = lapic_id();
    __atomic_store_n(&g_cpus[idx].online, 1, __ATOMIC_RELEASE);
    scheduler_ap_enter(idx, ap_stacks[idx] + AP_STACK_SIZE - 16);
}

void smp_init(void) {
    char word[16];
    uint64_t want = 1;
    uint8_t *tramp = (uint8_t *)phys_to_virt(AP_TRAMPOLINE_PHYS);
    size_t len = (size_t)(ap_tramp_end - ap_tramp_start);
    unsigned up = 1;

    if (!cmdline_get("coal.smp", 0, word, sizeof(word))) return;
    if (strcmp(word, "all") == 0) want = MAX_CPUS;
    else if (!cmdline_number(word, NULL, &want)) return;
    if (want > MAX_CPUS) want = MAX_CPUS;
    if (acpi_cpu_count() && want > acpi_cpu_count()) want = acpi_cpu_count();     /* no INIT/SIPI to CPUs that are not there */
    if (want <= 1) return;
    if (!lapic_ready()) { LOG_WARN("no local APIC: staying on one CPU"); return; }
    cpu_save_boot_state();
    g_cpus[0].apic_id = lapic_id();
    memcpy(tramp, ap_tramp_start, len);
    for (uint32_t i = 1, next = 0; i < want; i++) {
        uint32_t target = i;

        if (acpi_cpu_count()) {                     /* the next MADT entry that is not the boot CPU */
            while (next < acpi_cpu_count() && acpi_cpu_apic_id(next) == g_cpus[0].apic_id) next++;
            if (next == acpi_cpu_count()) break;
            target = acpi_cpu_apic_id(next++);
        }
        *(volatile uint64_t *)(tramp + (ap_tramp_stack - ap_tramp_start)) = (uint64_t)(ap_stacks[i] + AP_STACK_SIZE);
        *(volatile uint32_t *)(tramp + (ap_tramp_cr3 - ap_tramp_start)) = (uint32_t)(uintptr_t)boot_pml4;
        *(volatile uint32_t *)(tramp + (ap_tramp_index - ap_tramp_start)) = i;
        asm volatile("mfence" ::: "memory");
        lapic_start_ap(target, (uint8_t)(AP_TRAMPOLINE_PHYS >> 12));
        for (unsigned t = 0; t < AP_WAIT_MS * 10 && !__atomic_load_n(&g_cpus[i].online, __ATOMIC_ACQUIRE); t++) {
            uint64_t t0 = tsc_read(), span = (uint64_t)clock_tsc_khz() / 10;   /* 100 us */

            while (tsc_read() - t0 < span) asm volatile("pause");
        }
        if (!g_cpus[i].online) { LOG_WARN("cpu %u (apic id %u) did not start", i, target); break; }
        up++;
    }
    LOG_INFO("%u of %u CPUs up", up, (unsigned)want);
    if (up > 1) {
        char w[24];
        uint64_t n;

        if (cmdline_get("coal.bkl_wrap", 0, w, sizeof w) && cmdline_number(w, NULL, &n) && n && n <= 0xFFFFFFFFu)
            g_bkl_first_ticket = (uint32_t)(0u - (uint32_t)n);      /* test option: the ticket counter wraps after n acquisitions */
        bkl_go_smp(up);                         /* ticket mode: this CPU keeps the lock as ticket 0 */
        __atomic_store_n(&g_smp_go, 1, __ATOMIC_RELEASE);
    }
}
