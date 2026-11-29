/**
 * @file signal.h
 * @brief Linux signal numbers (x86_64). Only default actions are implemented.
 */
#ifndef SIGNAL_H
#define SIGNAL_H

#include <kernel/core/types.h>

/** Who sent a pending signal, for siginfo: si_code (SI_USER, SI_TKILL, SI_KERNEL) and the sender's group id. */
struct sigsrc { int32_t code; uint32_t pid; };
#define SI_USER   0
#define SI_KERNEL 0x80
#define SI_TKILL  (-6)

#define SIGHUP    1
#define SIGINT    2
#define SIGQUIT   3
#define SIGILL    4
#define SIGTRAP   5
#define SIGABRT   6
#define SIGBUS    7
#define SIGFPE    8
#define SIGKILL   9
#define SIGUSR1  10
#define SIGSEGV  11
#define SIGUSR2  12
#define SIGPIPE  13
#define SIGALRM  14
#define SIGTERM  15
#define SIGCHLD  17
#define SIGCONT  18
#define SIGSTOP  19
#define SIGTSTP  20
#define SIGTTIN  21
#define SIGTTOU  22
#define SIGURG   23
#define SIGXCPU  24
#define SIGXFSZ  25
#define SIGWINCH 28

/* Signal sets have Linux's layout: bit n-1 is signal n (1..64). */
#define SIGBIT(sig) (1ull << ((sig) - 1))

/* How the target treats a signal right now; answered by the system call layer. */
#define SIGDISP_DEFAULT 0       /* default action */
#define SIGDISP_IGNORE  1       /* SIG_IGN: drop it */
#define SIGDISP_HOLD    2       /* blocked or has a user handler: keep it pending */
struct pcb;
int signal_disposition(struct pcb *p, int sig);

/* Before returning to user mode: builds an rt signal frame for one pending signal that has a handler. */
struct isr_frame;
#define SIGNAL_NO_RESTART (-1)

void signal_deliver(struct isr_frame *regs, int restart_nr);

/** Signal numbers are 1..NSIG; NSIG itself is defined in process.h. */

/**
 * The one place signals take effect. Every return to ring 3 (system call exit,
 * interrupt or exception return) calls it: a pending signal with the default
 * action ends the process, one with a handler gets its frame. Kernel code is
 * never interrupted by a signal; blocking calls return -EINTR instead.
 * restart_nr is the number of a restartable system call that just returned -EINTR (SIGNAL_NO_RESTART otherwise):
 * if the handler that gets delivered has SA_RESTART, the call is re-issued after the handler returns.
 */
void signal_return_to_user(struct isr_frame *regs, int restart_nr);

/** pselect6: installs the user's sigset at uset as the blocked mask until signal_mask_restore() or a handler returns. */
long signal_mask_swap(uintptr_t uset, size_t size);
/** Puts back the mask saved by signal_mask_swap() unless a handler frame took over that job. */
void signal_mask_restore(void);

/** True if a deliverable signal is pending for the current thread (blocking calls give up). */
bool signal_pending(void);

/** The signals the thread could take now: its own and the group's, minus the blocked ones. */
uint64_t signal_ready(const struct pcb *p);

/** Removes sig from the pending sets of p and its group; false if another thread took it first. */
bool signal_claim(struct pcb *p, int sig);

/** Queues sig for one thread (tkill, tgkill, SIGPIPE) unless it ignores it. p must be the caller or be protected by the tasklist lock. */
void signal_send_thread(struct pcb *p, int sig);
void signal_send_thread_from(struct pcb *p, int sig, struct sigsrc src);
/** Queues sig for a thread group (kill): the first thread that does not block it takes it. Not for interrupt context unless it holds no lock. */
struct tgroup;
/** May the process `me` signal group g (kill(2) permission rules)? me == NULL: the kernel itself. */
bool signal_permitted(const struct pcb *me, int sig, const struct tgroup *g);
void signal_send_group(struct tgroup *tg, int sig);
void signal_send_group_locked(struct tgroup *tg, int sig);
void signal_send_group_locked_from(struct tgroup *tg, int sig, struct sigsrc src);       /* the tasklist lock is held */

/** Raises a CPU-fault signal on the current process; a blocked or ignored one is reset to the default action. */
void signal_force(int sig);

#endif
