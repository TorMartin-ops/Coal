/*
 * System call layer: the Linux x86_64 ABI (see <libc/syscall_numbers.h>).
 *
 * One table indexed by the Linux number. Arguments arrive in RDI, RSI, RDX, R10, R8, R9; the result
 * (or -errno) goes back in RAX. Entered with the SYSCALL instruction (syscall.asm).
 */
#ifndef KERNEL_CPU_SYSCALL_H
#define KERNEL_CPU_SYSCALL_H

#include <libc/syscall_numbers.h>
#include <kernel/cpu/isr_frame.h>
#include <kernel/cpu/linux_abi.h>

#define NR_SYSCALLS 453

/** Entry point called by syscall.asm with the saved register frame. */
void syscall_dispatch(isr_frame_t *regs);
/** The way out to user mode, with interrupts off: the due task switch and the signals that arrived meanwhile. */
void syscall_exit_work(isr_frame_t *regs);

/** Programs STAR, LSTAR and FMASK for this CPU. */
void syscall_init(void);

#endif
