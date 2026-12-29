/**
 * Signals: SIGCHLD/SIGCONT/SIGURG/SIGWINCH and the job control stops are
 * ignored by default, everything else terminates the target's thread group. A signal is a bit in a pending set:
 * pending_signals of one thread (tkill, faults) or shared_pending of the group (kill). Signals the target blocks or
 * handles in user mode (signal_disposition() == SIGDISP_HOLD) stay pending and are delivered by the system call
 * layer, the rest act when a thread of the group next returns to user mode.
 */
#include <kernel/process/process.h>
#include <kernel/debug/racecheck.h>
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

/* A pending signal that has no effect (ignored, or ignored by default) must not interrupt a system call: SIGCHLD stays pending when
 * a thread blocks it (musl does around fork) and the group's other threads would see it as ready. */
bool signal_pending(void) {
    pcb_t *p = get_current_process();
    uint64_t ready;

    if (!p || !p->tg) return false;
    ready = signal_ready(p);
    for (int sig = 1; ready && sig <= NSIG; sig++) {
        int disp;

        if (!(ready & SIGBIT(sig))) continue;
        disp = signal_disposition(p, sig);
        if (p->sig_waiting & SIGBIT(sig)) return true;          /* sigtimedwait / sigwaitinfo wait for it, whatever its disposition */
        if (disp != SIGDISP_IGNORE && !(disp == SIGDISP_DEFAULT && (SIGBIT(sig) & IGNORED_BY_DEFAULT))) return true;
        ready &= ~SIGBIT(sig);
    }
    return false;
}

struct sigact signal_action_get(pcb_t *p, int sig) {
    uintptr_t flags = local_irq_save();
    struct sigact act = p->sighand->act[sig];

    local_irq_restore(flags);
    return act;
}

void signal_action_set(pcb_t *p, int sig, const struct sigact *act) {
    uintptr_t flags = local_irq_save();

    p->sighand->act[sig] = *act;
    local_irq_restore(flags);
}

bool signal_claim(pcb_t *p, int sig) {
    uint64_t bit = SIGBIT(sig);

    /* The sender is noted before the bit is set and read after it is cleared, without a lock: signals are not queued, and a second
     * one that arrives in between replaces the first's sender. One word each. */
    if (__atomic_fetch_and(&p->pending_signals, ~bit, __ATOMIC_ACQ_REL) & bit) { p->sig_claimed = RACE_BENIGN(p->sig_src[sig]); return true; }
    if (!(__atomic_fetch_and(&p->tg->shared_pending, ~bit, __ATOMIC_ACQ_REL) & bit)) return false;
    p->sig_claimed = RACE_BENIGN(p->tg->sig_src[sig]);
    return true;
}

bool signal_return_to_user(isr_frame_t *regs, int restart_nr) {
    pcb_t *p = get_current_process();
    uint64_t pending = RACE_BENIGN(p->pending_signals | p->tg->shared_pending);    /* atomically changed words; each signal is claimed atomically below */

    bool took = false;

    if (!pending) return false;
    if (p->exec_kill) {                     /* execve() in another thread: leave without a word */
        asm volatile("sti");
        thread_exit(0);
    }
    for (int sig = 1; pending && sig <= NSIG; sig++) {
        if ((pending & SIGBIT(sig)) && signal_disposition(p, sig) == SIGDISP_DEFAULT) {
            if (!signal_claim(p, sig)) continue;
            took = true;
            if (SIGBIT(sig) & IGNORED_BY_DEFAULT) continue;     /* held while blocked, harmless now */
            asm volatile("sti");            /* exiting may block; interrupt and exception gates enter with IRQs off */
            process_exit(sig);              /* wait status of a signalled process is the signal number */
        }
    }
    return signal_deliver(regs, restart_nr) || took;
}

void signal_force(int sig) {
    pcb_t *p = get_current_process();

    if (RACE_BENIGN(p->sighand->act[sig].handler) <= SIG_IGN || (p->sig_blocked & SIGBIT(sig))) {      /* one word */
        signal_action_set(p, sig, &(struct sigact){0});
        p->sig_blocked &= ~SIGBIT(sig);
    }
    __atomic_fetch_or(&p->pending_signals, SIGBIT(sig), __ATOMIC_ACQ_REL);
}

/* True if sig sent to t has no effect at all. A blocked signal is never dropped: it may be waited for. */
static bool discarded(pcb_t *t, int sig) {
    int disp = signal_disposition(t, sig);

    if (t->task.state != TASK_ZOMBIE && ((SIGNAL_BLOCKED_NOW(t) | t->sig_waiting) & SIGBIT(sig))) return false;
    return t->task.state == TASK_ZOMBIE || disp == SIGDISP_IGNORE ||
           (disp == SIGDISP_DEFAULT && (SIGBIT(sig) & IGNORED_BY_DEFAULT));
}

void signal_send_thread(pcb_t *p, int sig) { signal_send_thread_from(p, sig, (struct sigsrc){ SI_KERNEL, 0 }); }

void signal_send_thread_from(pcb_t *p, int sig, struct sigsrc src) {
    if (discarded(p, sig)) return;
    p->sig_src[sig] = src;
    __atomic_fetch_or(&p->pending_signals, SIGBIT(sig), __ATOMIC_ACQ_REL);
    signal_fd_notify();
    if (!(SIGNAL_BLOCKED_NOW(p) & SIGBIT(sig)))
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
        if (SIGNAL_BLOCKED_NOW(t) & SIGBIT(sig)) continue;
        scheduler_wake(&t->task);           /* one thread is enough: the first that takes it clears the bit */
        break;
    }
}

void signal_send_group(tgroup_t *tg, int sig) {
    uintptr_t flags = tasklist_lock();
    signal_send_group_locked(tg, sig);
    tasklist_unlock(flags);
}

/* Linux kill_ok_by_cred(): the sender's real or effective uid is the target's real or saved uid. SIGCONT also goes
 * to the sender's own session. CAP_KILL may signal anyone. */
bool signal_permitted(const pcb_t *me, int sig, const tgroup_t *g) {
    const pcb_t *t = g->threads;

    if (!me || !t || cred_capable(me, CAP_KILL)) return true;
    if (me->uid[1] == t->uid[0] || me->uid[1] == t->uid[2] || me->uid[0] == t->uid[0] || me->uid[0] == t->uid[2]) return true;
    return sig == SIGCONT && me->tg->sid == g->sid;
}

/* A caller with `from` set is a process sending the signal and is subject to the permission rules. */
static int kill_locked(int pid, int sig, struct sigsrc src, bool from_user) {
    pcb_t *cur = get_current_process(), *me = from_user ? cur : NULL;
    tgroup_t *g;
    int retval, hits = 0;

    if (sig < 0 || sig > NSIG) return -EINVAL;
    if (pid == 0 && !cur) return -ESRCH;
    if (pid > 0) {
        g = tg_find((uint32_t)pid);
        if (!g) return -ESRCH;
        if (!signal_permitted(me, sig, g)) return -EPERM;
        if (sig) signal_send_group_locked_from(g, sig, src);
        return 0;
    }
    if (pid == -1) {                                /* everything but init and the caller: the last real error counts, EPERM does not */
        retval = 0;
        for (g = tg_all(); g; g = g->all_next) {
            if (g->tgid <= 1 || (me && g == me->tg)) continue;
            hits++;
            if (!signal_permitted(me, sig, g)) continue;
            if (sig) signal_send_group_locked_from(g, sig, src);
        }
        return hits ? retval : -ESRCH;
    }
    uint32_t pgid = pid == 0 ? cur->tg->pgid : 0u - (uint32_t)pid;      /* not -pid: INT_MIN */
    retval = -ESRCH;
    for (g = tg_all(); g; g = g->all_next) {
        if (g->pgid != pgid) continue;
        if (!signal_permitted(me, sig, g)) { if (retval == -ESRCH) retval = -EPERM; continue; }
        retval = 0;
        if (sig) signal_send_group_locked_from(g, sig, src);
    }
    return retval;
}

int process_kill_from(int pid, int sig, uint32_t from) {
    uintptr_t flags = tasklist_lock();
    int r = kill_locked(pid, sig, (struct sigsrc){ SI_USER, from }, true);
    tasklist_unlock(flags);
    return r;
}

int process_kill(int pid, int sig) {
    uintptr_t flags = tasklist_lock();
    int r = kill_locked(pid, sig, (struct sigsrc){ SI_KERNEL, 0 }, false);
    tasklist_unlock(flags);
    return r;
}
