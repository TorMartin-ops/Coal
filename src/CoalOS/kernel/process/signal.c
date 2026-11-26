/**
 * Signals: SIGCHLD/SIGCONT/SIGURG/SIGWINCH and the job control stops are
 * ignored by default, everything else terminates the target's thread group. A signal is a bit in a pending set:
 * pending_signals of one thread (tkill, faults) or shared_pending of the group (kill). Signals the target blocks or
 * handles in user mode (signal_disposition() == SIGDISP_HOLD) stay pending and are delivered by the system call
 * layer, the rest act when a thread of the group next returns to user mode.
 */
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/isr_frame.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/event.h>

#define IGNORED_BY_DEFAULT (SIGBIT(SIGCHLD) | SIGBIT(SIGCONT) | SIGBIT(SIGURG) | SIGBIT(SIGWINCH) | \
                            SIGBIT(SIGSTOP) | SIGBIT(SIGTSTP) | SIGBIT(SIGTTIN) | SIGBIT(SIGTTOU))

uint64_t signal_ready(const pcb_t *p) {
    return (__atomic_load_n(&p->pending_signals, __ATOMIC_ACQUIRE) | __atomic_load_n(&p->tg->shared_pending, __ATOMIC_ACQUIRE)) &
           ~p->sig_blocked;
}

bool signal_pending(void) {
    pcb_t *p = get_current_process();
    return p && p->tg && signal_ready(p);
}

bool signal_claim(pcb_t *p, int sig) {
    uint64_t bit = SIGBIT(sig);

    if (__atomic_fetch_and(&p->pending_signals, ~bit, __ATOMIC_ACQ_REL) & bit) { p->sig_claimed = p->sig_src[sig]; return true; }
    if (!(__atomic_fetch_and(&p->tg->shared_pending, ~bit, __ATOMIC_ACQ_REL) & bit)) return false;
    p->sig_claimed = p->tg->sig_src[sig];
    return true;
}

void signal_return_to_user(isr_frame_t *regs, int restart_nr) {
    pcb_t *p = get_current_process();
    uint64_t pending = p->pending_signals | p->tg->shared_pending;

    if (!pending) return;
    if (p->exec_kill) {                     /* execve() in another thread: leave without a word */
        asm volatile("sti");
        thread_exit(0);
    }
    for (int sig = 1; pending && sig <= NSIG; sig++) {
        if ((pending & SIGBIT(sig)) && signal_disposition(p, sig) == SIGDISP_DEFAULT) {
            if (!signal_claim(p, sig)) continue;
            if (SIGBIT(sig) & IGNORED_BY_DEFAULT) continue;     /* held while blocked, harmless now */
            asm volatile("sti");            /* exiting may block; interrupt and exception gates enter with IRQs off */
            process_exit(sig);              /* wait status of a signalled process is the signal number */
        }
    }
    signal_deliver(regs, restart_nr);
}

void signal_force(int sig) {
    pcb_t *p = get_current_process();

    if (p->sighand->act[sig].handler <= SIG_IGN || (p->sig_blocked & SIGBIT(sig))) {
        p->sighand->act[sig] = (struct sigact){0};
        p->sig_blocked &= ~SIGBIT(sig);
    }
    __atomic_fetch_or(&p->pending_signals, SIGBIT(sig), __ATOMIC_ACQ_REL);
}

/* True if sig sent to t has no effect at all. A blocked signal is never dropped: it may be waited for. */
static bool discarded(pcb_t *t, int sig) {
    int disp = signal_disposition(t, sig);

    if (t->task.state != TASK_ZOMBIE && ((t->sig_blocked | t->sig_waiting) & SIGBIT(sig))) return false;
    return t->task.state == TASK_ZOMBIE || disp == SIGDISP_IGNORE ||
           (disp == SIGDISP_DEFAULT && (SIGBIT(sig) & IGNORED_BY_DEFAULT));
}

void signal_send_thread(pcb_t *p, int sig) { signal_send_thread_from(p, sig, (struct sigsrc){ SI_KERNEL, 0 }); }

void signal_send_thread_from(pcb_t *p, int sig, struct sigsrc src) {
    if (discarded(p, sig)) return;
    p->sig_src[sig] = src;
    __atomic_fetch_or(&p->pending_signals, SIGBIT(sig), __ATOMIC_ACQ_REL);
    signal_fd_notify();
    if (!(p->sig_blocked & SIGBIT(sig)))
        scheduler_wake(&p->task);           /* a blocked call returns -EINTR */
}

void signal_send_group_locked(tgroup_t *tg, int sig) { signal_send_group_locked_from(tg, sig, (struct sigsrc){ SI_KERNEL, 0 }); }

void signal_send_group_locked_from(tgroup_t *tg, int sig, struct sigsrc src) {
    pcb_t *t = tg->threads;

    if (!t || tg->zombie || discarded(t, sig)) return;
    tg->sig_src[sig] = src;
    __atomic_fetch_or(&tg->shared_pending, SIGBIT(sig), __ATOMIC_ACQ_REL);
    signal_fd_notify();
    for (; t; t = t->thread_next) {
        if (t->sig_blocked & SIGBIT(sig)) continue;
        scheduler_wake(&t->task);           /* one thread is enough: the first that takes it clears the bit */
        break;
    }
}

void signal_send_group(tgroup_t *tg, int sig) {
    uintptr_t flags = tasklist_lock();
    signal_send_group_locked(tg, sig);
    tasklist_unlock(flags);
}

static int kill_locked(int pid, int sig, struct sigsrc src) {
    pcb_t *me = get_current_process();
    tgroup_t *g;
    int hits = 0;

    if (sig < 0 || sig > NSIG) return -EINVAL;
    if (pid == 0 && !me) return -ESRCH;
    if (pid > 0) {
        g = tg_find((uint32_t)pid);
        if (!g) return -ESRCH;
        if (sig) signal_send_group_locked_from(g, sig, src);
        return 0;
    }
    uint32_t pgid = pid == 0 ? me->tg->pgid : (uint32_t)-pid;
    for (g = tg_all(); g; g = g->all_next) {
        if (pid == -1 ? g->tgid <= 1 || (me && g == me->tg) : g->pgid != pgid) continue;
        hits++;
        if (sig) signal_send_group_locked_from(g, sig, src);
    }
    return hits ? 0 : -ESRCH;
}

int process_kill_from(int pid, int sig, uint32_t from) {
    uintptr_t flags = tasklist_lock();
    int r = kill_locked(pid, sig, (struct sigsrc){ SI_USER, from });
    tasklist_unlock(flags);
    return r;
}

int process_kill(int pid, int sig) {
    uintptr_t flags = tasklist_lock();
    int r = kill_locked(pid, sig, (struct sigsrc){ SI_KERNEL, 0 });
    tasklist_unlock(flags);
    return r;
}
