/**
 * @file futex.h
 * @brief Fast user-space mutexes: wait queues keyed by address (see futex.c).
 */
#ifndef KERNEL_PROCESS_FUTEX_H
#define KERNEL_PROCESS_FUTEX_H

#include <kernel/process/process.h>

/** futex(2). */
long do_futex(uintptr_t uaddr, int op, uint32_t val, uintptr_t utime, uintptr_t uaddr2, uint32_t val3);

/** Thread exit: handles the robust futex list, then clears and wakes CLONE_CHILD_CLEARTID. The address space must still be there. */
void futex_exit(pcb_t *p);

/** execve: the old image is going away; if other tasks (a vfork parent) still use it, clear and wake the child tid there. */
void futex_exit_mm(pcb_t *p, mm_struct_t *old_mm);

/** Every waiter with its key, for stall_dump (no locks: the system may be hung while one is held). */
void futex_dump(void);

#endif
