/**
 * @file syscall_fast.h
 * @brief System calls that run without the big kernel lock.
 *
 * With several CPUs syscall_entry first tries the call's fast version, if it has one (g_fast in syscall_fast.c). It runs before the big
 * kernel lock is asked for, with interrupts off from entry to exit, and either does the whole call or changes nothing that the program
 * or the ordinary version could notice and answers FAST_BACK: then the lock is taken and the ordinary version runs, as if the
 * attempt had not been made (Linux's path walk does the same: a walk under RCU that meets anything unusual starts again with locks).
 *
 * What a fast version may do. It never sleeps, never takes the big kernel lock, never sends a TLB shootdown, and it is short: 64 KiB of
 * copying at most, because shootdowns and interrupts for this CPU wait for it. It may use:
 *  - data under a spinlock (a spinlock waits with this CPU's TLB requests served, spinlock.c);
 *  - data under a mutex, with mutex_fast_lock(): the mutex is free or the call goes back;
 *  - objects it has a reference to. Giving back the last one may have to sleep: leave it in fast_call.put;
 *  - the current task's own fields, and single words for which any value of the last moment is right;
 *  - user memory with _raw_copy_to_user(): a page that is not there or not writable ends the copy short and the call goes back
 *    (syscall_fast_fault). Another CPU that unmaps the page waits for this one, as it waits for a CPU in user mode. NOT with
 *    _raw_copy_from_user(): the pages of a PROT_NONE mapping are present for the kernel, only the lock's path checks the mapping.
 * Data whose only protection is "interrupts off" or "the big kernel lock" (wait queues, run states, page tables) is out of bounds.
 *
 * Boot options: coal.bkl=NAME,NAME.. (or all) leaves these calls under the lock; coal.fast1=1 uses the fast versions with one CPU too.
 */
#ifndef KERNEL_CPU_SYSCALL_FAST_H
#define KERNEL_CPU_SYSCALL_FAST_H

#include <kernel/cpu/idt.h>
#include <kernel/fs/vfs/sys_file.h>

struct fast_call {
    sys_file_t *put;                    /* a reference that turned out to be the last: dropped once the lock is held */
};

/* What syscall_enter_smp() tells syscall.asm. */
enum { SYSCALL_LOCKED = 0, SYSCALL_DONE = 1, SYSCALL_DUE = 2 };

extern uint8_t g_syscall_smp;           /* syscall_entry asks syscall_enter_smp() instead of marking the lock taken */

/** Reads the boot options. After smp_init(). */
void syscall_fast_init(void);

/** A page fault taken without the big kernel lock in a fast version: true if it was a copy to user memory, which now ends short. */
bool syscall_fast_fault(isr_frame_t *frame);

/** Sums over the CPUs (/proc/bklstat). */
void syscall_fast_stat(uint64_t *done, uint64_t *back);

/* The fast versions; read_fast.c. */
long sc_read_fast(const isr_frame_t *r, struct fast_call *fc);

#endif
