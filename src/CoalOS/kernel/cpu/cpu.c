/**
 * @file cpu.c
 * @brief Boot CPU bring-up: per-CPU data, segment tables and the CPU features the kernel relies on.
 */
#define LOG_MODULE "cpu"
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/gdt.h>
#include <kernel/cpu/msr.h>
#include <kernel/sync/bkl.h>
#include <kernel/cpu/syscall.h>
#include <kernel/core/log.h>

#define CPUID7_EBX_FSGSBASE (1u << 0)
#define CPUID7_EBX_SMEP     (1u << 7)
#define CPUID7_EBX_SMAP     (1u << 20)

bool g_cpu_smap, g_cpu_fsgsbase;
uint64_t g_percpu_lo, g_percpu_hi;                /* the per-CPU structures: what a kernel GS base can be (isr_paranoid) */
volatile bool g_percpu_ready;

struct percpu g_cpus[MAX_CPUS];
static uint64_t boot_cr0, boot_cr4, boot_efer;

static void cpuid_count(uint32_t leaf, uint32_t sub, uint32_t *a, uint32_t *b, uint32_t *c, uint32_t *d) {
    asm volatile("cpuid" : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d) : "0"(leaf), "2"(sub));
}

void cpu_init_boot(void) {
    struct percpu *cpu = &g_cpus[0];
    uint32_t a, b = 0, c, d, max_leaf;
    uint64_t cr4 = read_cr4();

    cpu->self = cpu;
    cpu->id = 0;
    g_percpu_lo = (uint64_t)cpu;
    g_percpu_hi = (uint64_t)(g_cpus + MAX_CPUS);
    gdt_init(cpu);                                  /* loads null into gs: set its base afterwards */
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    g_percpu_ready = true;
    bkl_init_boot();                                /* the boot CPU runs the kernel with the big lock */

    cpuid_count(0, 0, &max_leaf, &b, &c, &d);
    b = 0;
    if (max_leaf >= 7) cpuid_count(7, 0, &a, &b, &c, &d);
    if (b & CPUID7_EBX_SMEP) cr4 |= CR4_SMEP;
    if (b & CPUID7_EBX_SMAP) { cr4 |= CR4_SMAP; g_cpu_smap = true; }
    if (b & CPUID7_EBX_FSGSBASE) { cr4 |= CR4_FSGSBASE; g_cpu_fsgsbase = true; }
    write_cr4(cr4);

    wrmsr(MSR_EFER, rdmsr(MSR_EFER) | EFER_SCE);
    syscall_init();
    LOG_INFO("smep %s, smap %s, fsgsbase %s", (b & CPUID7_EBX_SMEP) ? "on" : "off", g_cpu_smap ? "on" : "off",
             g_cpu_fsgsbase ? "on" : "off");
}

void cpu_save_boot_state(void) {
    boot_cr0 = read_cr0();
    boot_cr4 = read_cr4();
    boot_efer = rdmsr(MSR_EFER);
}

void cpu_init_ap(uint32_t idx) {
    struct percpu *cpu = &g_cpus[idx];

    cpu->self = cpu;
    cpu->id = idx;
    gdt_init(cpu);
    wrmsr(MSR_GS_BASE, (uint64_t)cpu);
    wrmsr(MSR_KERNEL_GS_BASE, 0);
    write_cr4(boot_cr4);
    write_cr0(boot_cr0);                            /* TS set: the FPU is lazy, as on the boot CPU */
    wrmsr(MSR_EFER, boot_efer);
    syscall_init();
}

void cpu_set_kernel_stack(uint64_t top) {
    struct percpu *cpu = this_cpu();

    cpu->tss.rsp0 = top;
    cpu->kernel_rsp = top;
}

void cpu_set_user_bases(uint64_t fs, uint64_t gs) {
    struct percpu *cpu = this_cpu();

    if (fs != cpu->user_fs) { wrmsr(MSR_FS_BASE, fs); cpu->user_fs = fs; }
    if (gs != cpu->user_gs) { wrmsr(MSR_KERNEL_GS_BASE, gs); cpu->user_gs = gs; }
}

void cpu_get_user_bases(uint64_t *fs, uint64_t *gs) {
    struct percpu *cpu = this_cpu();

    if (g_cpu_fsgsbase) {                           /* user code may have set its bases without the kernel's help */
        asm volatile("rdfsbase %0" : "=r"(cpu->user_fs));
        cpu->user_gs = rdmsr(MSR_KERNEL_GS_BASE);   /* swapgs parked the user's GS base here on entry: no swapgs, no window */
    }
    *fs = cpu->user_fs;
    *gs = cpu->user_gs;
}
