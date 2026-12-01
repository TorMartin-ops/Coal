/**
 * @file paging_fault.c
 * @brief Page-fault entry from the ISR (user-mode faults only; kernel-mode
 *        faults are handled by the exception-table fixup).
 */

#define LOG_MODULE "pf"

#include <kernel/memory/paging.h>
#include <kernel/memory/mm.h>
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/core/log.h>
#include <kernel/lib/assert.h>
#include <kernel/cpu/idt.h>
#include <kernel/cpu/exception_table.h>
#include <kernel/cpu/msr.h>
#include <kernel/memory/kfence.h>

void page_fault_handler(isr_frame_t *regs) {
    uintptr_t addr = read_cr2();

    if (!(regs->err_code & PAGE_FAULT_USER)) {
#ifdef COAL_DEBUG_KERNEL
        if (kfence_handle_fault(addr, regs))
            return;                             /* reported; the access goes on */
#endif
        uint64_t fixup = find_exception_fixup(regs->rip);
        if (!fixup) kernel_fault_panic(regs);
        /* A user access inside a copy loop. Resolve the fault as a user-mode access would be (demand-zero, copy on write: another
         * thread of the process can fork or unmap between the check that made the page usable and the copy), and resume the
         * copy; only a fault that cannot be resolved (no mapping, wrong permissions) ends the copy short. */
        pcb_t *kp = get_current_process();

        if (kp && kp->mm && addr < USER_SPACE_MAX && !(regs->err_code & PAGE_FAULT_INSTR)) {
            struct task_fault *tf = &kp->task.kfault;

            if (tf->rip == regs->rip && tf->addr == addr) tf->count++;
            else { tf->rip = regs->rip; tf->addr = addr; tf->count = 0; }
            if (tf->count < 8 && mm_fault(kp->mm, addr, regs->err_code) == VM_FAULT_OK) {
                asm volatile("invlpg (%0)" : : "r"(addr) : "memory");     /* this CPU's entry may be the stale one */
                return;                         /* the instruction runs again */
            }
        }
        regs->rip = fixup;
        return;
    }

    pcb_t *p = get_current_process();
    int r = (p && p->mm) ? mm_fault(p->mm, addr, regs->err_code) : VM_FAULT_SEGV;
    if (r == VM_FAULT_OOM) {
        signal_force(SIGKILL);                  /* mm_fault() already ran the OOM killer and logged the victim */
    } else if (r == VM_FAULT_BUS) {
        KLOG_WARN(LOG_MODULE, "PID %u: bus error at %#lx (rip %#lx)", (unsigned)p->pid, (unsigned long)addr, (unsigned long)regs->rip);
        signal_force(SIGBUS);
    } else if (r != VM_FAULT_OK) {
        char where[96];

        mm_describe(p->mm, addr, where, sizeof where);
        KLOG_WARN(LOG_MODULE, "PID %u: segmentation fault at %#lx (rip %#lx, err %#lx, %s)", (unsigned)p->pid,
                  (unsigned long)addr, (unsigned long)regs->rip, (unsigned long)regs->err_code, where);
        signal_force(SIGSEGV);
    }
}
