/**
 * @file fpu.c
 * @brief Lazy x87/SSE switching. The registers belong to fpu_owner; CR0.TS is set whenever the running
 *        task is not the owner, so its first FPU or SSE instruction raises #NM and swaps the state in.
 *
 * Invariant: while a process runs, CR0.TS is clear exactly when it is fpu_owner. The kernel itself is built
 * with -mgeneral-regs-only and never touches these registers.
 */
#include <kernel/process/fpu.h>
#include <kernel/cpu/idt.h>
#include <kernel/cpu/percpu.h>
#include <kernel/sync/bkl.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/msr.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

#define NM_VECTOR 7
#define FCW_DEFAULT   0x037F
#define MXCSR_DEFAULT 0x1F80

#define MXCSR_OFFSET      24
#define MXCSR_MASK_OFFSET 28
#define MXCSR_MASK_LEGACY 0xFFBF            /* what FXSAVE reports as zero: the CPU predates the field */

#define fpu_owner (this_cpu()->fpu_owner)       /* per CPU: lazy switching, see fpu_task_switch() */
static uint32_t mxcsr_mask = MXCSR_MASK_LEGACY;        /* MXCSR bits the CPU implements; FXRSTOR faults on any other */

static uint8_t fpu_init_image[FPU_AREA_SIZE] __attribute__((aligned(16)));   /* the state of a new process */

static inline void set_ts(void) { write_cr0(read_cr0() | CR0_TS); }

static uint8_t *area_of(pcb_t *p) {
    if (!p->fpu) {
        p->fpu_raw = kmalloc(FPU_AREA_SIZE + 16);
        if (!p->fpu_raw) return NULL;
        memset(p->fpu_raw, 0, FPU_AREA_SIZE + 16);    /* FXSAVE leaves bytes untouched: stale heap must not reach a signal frame */
        p->fpu = (uint8_t *)(((uintptr_t)p->fpu_raw + 15) & ~(uintptr_t)15);
    }
    return p->fpu;
}

static void store(uint8_t *area) { asm volatile("fxsave64 (%0)" : : "r"(area) : "memory"); }
static void load(const uint8_t *area) { asm volatile("fxrstor64 (%0)" : : "r"(area) : "memory"); }

/* #NM: the running process wants the FPU. */
static void device_not_available(isr_frame_t *frame) {
    pcb_t *cur = get_current_process();

    (void)frame;
    asm volatile("clts");
    if (!cur || fpu_owner == cur) return;
    if (fpu_owner) {
        uint8_t *a = area_of(fpu_owner);
        if (a) { store(a); fpu_owner->fpu_valid = true; }
    }
    fpu_owner = cur;
    load(cur->fpu_valid ? cur->fpu : fpu_init_image);
}

void fpu_init(void) {
    write_cr4(read_cr4() | CR4_OSFXSR | CR4_OSXMMEXCPT);
    write_cr0((read_cr0() & ~CR0_EM) | CR0_MP);
    {
        uint8_t probe[FPU_AREA_SIZE] __attribute__((aligned(16)));

        memset(probe, 0, sizeof(probe));
        asm volatile("clts");
        store(probe);
        if (*(uint32_t *)(probe + MXCSR_MASK_OFFSET)) mxcsr_mask = *(uint32_t *)(probe + MXCSR_MASK_OFFSET);
    }
    *(uint16_t *)fpu_init_image = FCW_DEFAULT;
    *(uint32_t *)(fpu_init_image + 24) = MXCSR_DEFAULT;
    set_ts();
    register_int_handler(NM_VECTOR, device_not_available, NULL);
}

void fpu_task_switch(const pcb_t *next) {
    if (g_ncpus > 1 && fpu_owner) {                 /* a task may run on another CPU next time: its registers go back to its area now */
        uint8_t *a = area_of(fpu_owner);

        if (a) { store(a); fpu_owner->fpu_valid = true; }
        fpu_owner = NULL;
    }
    if (next == fpu_owner) write_cr0(read_cr0() & ~CR0_TS);
    else set_ts();
}

/* The registers belong to `fpu_owner` until another task takes them in #NM, which stores them into the owner's area:
 * every check of the owner followed by an access to the area or the registers runs with interrupts off, or a task
 * switch in between would let the other task's #NM store over what was just written (or write a stale copy back). */
bool fpu_save_current(void) {
    pcb_t *cur = get_current_process();
    uintptr_t flags = local_irq_save();
    bool valid;

    if (fpu_owner == cur) {
        uint8_t *a = area_of(cur);
        if (!a) { local_irq_restore(flags); return false; }
        store(a);
        cur->fpu_valid = true;
    }
    valid = cur->fpu_valid;
    local_irq_restore(flags);
    return valid;
}

bool fpu_restore_current(const uint8_t *area) {
    pcb_t *cur = get_current_process();
    uint8_t *a;

    if (*(const uint32_t *)(area + MXCSR_OFFSET) & ~mxcsr_mask) return false;   /* FXRSTOR would raise #GP in the kernel */
    uintptr_t flags = local_irq_save();

    a = area_of(cur);
    if (a) {
        memcpy(a, area, FPU_AREA_SIZE);
        cur->fpu_valid = true;
        if (fpu_owner == cur) load(a);
    }
    local_irq_restore(flags);
    return true;
}

const uint8_t *fpu_area(const pcb_t *p) { return p->fpu; }

void fpu_fork(pcb_t *child, pcb_t *parent) {
    if (!fpu_save_current()) return;                /* the parent never used the FPU: the child starts clean */
    uint8_t *a = area_of(child);
    if (!a) return;
    memcpy(a, parent->fpu, FPU_AREA_SIZE);
    child->fpu_valid = true;
}

void fpu_exec_reset(pcb_t *p) {
    uintptr_t flags = local_irq_save();

    p->fpu_valid = false;
    if (fpu_owner == p) {
        fpu_owner = NULL;
        set_ts();                                   /* the next FPU instruction starts from the initial state */
    }
    local_irq_restore(flags);
}

/* The check of the owner and the store are one step, with interrupts off, like every other use of fpu_owner: a dead thread is
 * freed with interrupts on (the idle loop, a fork), and a clock event between the two switched to a task that took the registers
 * in #NM and became the owner; the store then cleared that owner, and the task's next FPU instruction loaded its saved area over
 * the registers it had just used (threads/fpu_reap). The pointer to this CPU's data is not good with interrupts on either. */
void fpu_release(pcb_t *p) {
    uintptr_t flags = local_irq_save();

    if (fpu_owner == p) fpu_owner = NULL;
    local_irq_restore(flags);
    kfree(p->fpu_raw);
    p->fpu_raw = p->fpu = NULL;
}
