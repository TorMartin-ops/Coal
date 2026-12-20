/**
 * @file syscall_signal.c
 * @brief Signal handlers: rt_sigaction, rt_sigprocmask, sigaltstack, delivery of one pending signal to a
 *        user handler on an x86_64 rt signal frame, rt_sigreturn.
 *
 * Delivery happens when a system call returns to user mode. Default actions (and the decision to hold a
 * signal) stay in kernel/process/signal.c, which asks signal_disposition() below.
 */

#include "syscall_internal.h"
#include <kernel/debug/racecheck.h>
#include <kernel/lib/string.h>
#include <kernel/process/fpu.h>
#include <kernel/cpu/gdt.h>
#include <kernel/memory/paging.h>
#include <kernel/drivers/wait.h>
#include <kernel/drivers/timer/pit.h>

#define KSIGSET_SIZE    8                       /* bytes in the kernel sigset_t */
#define UNBLOCKABLE     (SIGBIT(SIGKILL) | SIGBIT(SIGSTOP))
#define EFLAGS_USER     0x00040DD5u             /* CF PF AF ZF SF TF DF OF AC */
#define EFLAGS_IF       0x00000200u
#define EFLAGS_ENTRY    0x00040500u             /* DF, TF and AC are cleared on handler entry */
#define RED_ZONE        128
#define SA_ONSTACK      0x08000000u
#define SS_ONSTACK      1
#define SS_DISABLE      2
#define MINSIGSTKSZ     2048

struct sigcontext {
    uint64_t r8, r9, r10, r11, r12, r13, r14, r15, rdi, rsi, rbp, rbx, rdx, rax, rcx, rsp, rip, eflags;
    uint16_t cs, gs, fs, ss;
    uint64_t err, trapno, oldmask, cr2, fpstate, reserved[8];
};

struct linux_stack { uintptr_t sp; int32_t flags, pad; size_t size; };

struct ucontext {
    uint64_t uc_flags, uc_link;
    struct linux_stack uc_stack;
    struct sigcontext sc;
    uint64_t sigmask;
};

struct rt_sigframe {
    uint64_t pretcode;                          /* the handler "returns" into the user's SA_RESTORER stub */
    struct ucontext uc;
    uint8_t  info[128];                         /* siginfo_t: signo, code and sender */
};

_Static_assert(sizeof(struct sigcontext) == 256 && sizeof(struct ucontext) == 304, "x86_64 ucontext layout");

int signal_disposition(struct pcb *p, int sig) {
    uintptr_t h;

    if (sig == SIGKILL || sig == SIGSTOP) return SIGDISP_DEFAULT;
    h = RACE_BENIGN(p->sighand->act[sig].handler);      /* one word: the handler of before or after a sigaction() in another thread */
    if (h == SIG_IGN) return SIGDISP_IGNORE;
    return (SIGNAL_BLOCKED_NOW(p) & SIGBIT(sig)) || h > SIG_IGN ? SIGDISP_HOLD : SIGDISP_DEFAULT;
}

long sc_rt_sigaction(uint32_t sig, uintptr_t uact, uintptr_t uoact, size_t size) {
    pcb_t *ps = get_current_process();
    struct linux_sigaction act;

    if (size != KSIGSET_SIZE || sig == 0 || sig > NSIG) return -EINVAL;
    if (uact) {
        if (sig == SIGKILL || sig == SIGSTOP) return -EINVAL;
        if (copy_from_user(&act, (const void *)uact, sizeof(act)) != 0) return -EFAULT;
    }
    if (uoact) {
        struct sigact old = signal_action_get(ps, sig);

        if (copy_to_user((void *)uoact, &old, sizeof(old)) != 0) return -EFAULT;
    }
    if (uact) {
        signal_action_set(ps, sig, &(struct sigact){ act.handler, act.flags, act.restorer, act.mask });
        if (act.handler == SIG_IGN) {                   /* an ignored signal is discarded wherever it is pending */
            __atomic_fetch_and(&ps->pending_signals, ~SIGBIT(sig), __ATOMIC_ACQ_REL);
            __atomic_fetch_and(&ps->tg->shared_pending, ~SIGBIT(sig), __ATOMIC_ACQ_REL);
        }
    }
    return 0;
}

long sc_rt_sigprocmask(uint32_t how, uintptr_t uset, uintptr_t uoset, size_t size) {
    pcb_t *ps = get_current_process();
    uint64_t set = 0, old = ps->sig_blocked;

    if (size != KSIGSET_SIZE) return -EINVAL;
    if (uset) {
        if (copy_from_user(&set, (const void *)uset, sizeof(set)) != 0) return -EFAULT;
        set &= ~UNBLOCKABLE;
        switch (how) {
        case SIG_BLOCK:   ps->sig_blocked |= set; break;
        case SIG_UNBLOCK: ps->sig_blocked &= ~set; break;
        case SIG_SETMASK: ps->sig_blocked = set; break;
        default:          return -EINVAL;
        }
    }
    if (uoset && copy_to_user((void *)uoset, &old, sizeof(old)) != 0) return -EFAULT;
    return 0;
}

/* The alternate stack counts as in use while sp lies on it. */
static bool on_altstack(const pcb_t *p, uintptr_t sp) {
    return p->sigaltstack_sp && sp > p->sigaltstack_sp && sp <= p->sigaltstack_sp + p->sigaltstack_size;
}

long sc_sigaltstack(uintptr_t unew, uintptr_t uold) {
    pcb_t *p = get_current_process();
    isr_frame_t *regs = user_regs();
    struct linux_stack ss;

    if (uold) {
        struct linux_stack old = { p->sigaltstack_sp, p->sigaltstack_sp ? (on_altstack(p, regs->rsp) ? SS_ONSTACK : 0) : SS_DISABLE, 0,
                                   p->sigaltstack_size };
        if (copy_to_user((void *)uold, &old, sizeof(old)) != 0) return -EFAULT;
    }
    if (!unew) return 0;
    if (copy_from_user(&ss, (const void *)unew, sizeof(ss)) != 0) return -EFAULT;
    if (on_altstack(p, regs->rsp)) return -EPERM;
    if (ss.flags & SS_DISABLE) {
        p->sigaltstack_sp = 0;
        p->sigaltstack_size = 0;
        return 0;
    }
    if (ss.size < MINSIGSTKSZ) return -ENOMEM;
    p->sigaltstack_sp = ss.sp;
    p->sigaltstack_size = ss.size;
    return 0;
}

/* pselect6/ppoll: run with the caller's temporary mask; the old one comes back when the call ends or the handler returns. */
long signal_mask_swap(uintptr_t uset, size_t size) {
    pcb_t *p = get_current_process();
    uint64_t set;

    if (size != KSIGSET_SIZE) return -EINVAL;
    if (copy_from_user(&set, (const void *)uset, sizeof(set)) != 0) return -EFAULT;
    p->sig_saved = p->sig_blocked;
    p->sig_restore = true;
    p->sig_blocked = set & ~UNBLOCKABLE;
    return 0;
}

void signal_mask_restore(void) {
    pcb_t *p = get_current_process();

    if (p->sig_restore) {
        p->sig_blocked = p->sig_saved;
        p->sig_restore = false;
    }
}

bool signal_deliver(isr_frame_t *regs, int restart_nr) {
    pcb_t *p = get_current_process();
    uint64_t ready;
    int sig;

    if (!(ready = signal_ready(p))) return false;
    for (sig = 1; sig <= NSIG; sig++)
        if ((ready & SIGBIT(sig)) && RACE_BENIGN(p->sighand->act[sig].handler) > SIG_IGN && signal_claim(p, sig)) break;   /* a first look; the action is read whole below */
    if (sig > NSIG) return false;

    struct sigact act = signal_action_get(p, sig);
    struct rt_sigframe f;

    if (act.handler <= SIG_IGN) {               /* another thread changed the action between the look above and here */
        if (act.handler == SIG_DFL) __atomic_fetch_or(&p->pending_signals, SIGBIT(sig), __ATOMIC_ACQ_REL);    /* the default action, at the next return to user mode */
        return true;
    }

    if (!(act.flags & SA_RESTORER)) process_exit(SIGSEGV);     /* there is no default trampoline: Linux forces SIGSEGV here */

    if (restart_nr != SIGNAL_NO_RESTART && (act.flags & SA_RESTART)) {   /* the saved context re-executes "syscall" with the same arguments */
        regs->rax = restart_nr;
        regs->rip -= 2;
    }
    memset(&f, 0, sizeof(f));

    /* Below the red zone, or on the alternate stack; the FXSAVE image sits above the frame. */
    uintptr_t top = regs->rsp - RED_ZONE;
    if ((act.flags & SA_ONSTACK) && p->sigaltstack_sp && !on_altstack(p, regs->rsp))
        top = p->sigaltstack_sp + p->sigaltstack_size;
    uintptr_t fp = (top - FPU_AREA_SIZE) & ~(uintptr_t)63;
    uintptr_t sp = ((fp - sizeof(f)) & ~(uintptr_t)15) - 8;     /* rsp + 8 is 16-byte aligned at handler entry */

    f.pretcode = act.restorer;
    *(int32_t *)f.info = sig;
    *(int32_t *)(f.info + 8) = p->sig_claimed.code;          /* si_code, then si_pid and si_uid of _kill */
    *(uint32_t *)(f.info + 16) = p->sig_claimed.pid;
    uint64_t old_mask = p->sig_restore ? p->sig_saved : p->sig_blocked;     /* what sigreturn restores */
    p->sig_restore = false;
    f.uc.sigmask = old_mask;
    f.uc.uc_stack = (struct linux_stack){ p->sigaltstack_sp, p->sigaltstack_sp ? (on_altstack(p, regs->rsp) ? SS_ONSTACK : 0) : SS_DISABLE, 0,
                                          p->sigaltstack_size };
    f.uc.sc = (struct sigcontext){
        .r8 = regs->r8, .r9 = regs->r9, .r10 = regs->r10, .r11 = regs->r11, .r12 = regs->r12, .r13 = regs->r13,
        .r14 = regs->r14, .r15 = regs->r15, .rdi = regs->rdi, .rsi = regs->rsi, .rbp = regs->rbp, .rbx = regs->rbx,
        .rdx = regs->rdx, .rax = regs->rax, .rcx = regs->rcx, .rsp = regs->rsp, .rip = regs->rip,
        .eflags = regs->rflags, .cs = regs->cs, .ss = regs->ss, .oldmask = old_mask,
    };

    bool have_fpu = fpu_save_current();         /* the handler may use the FPU: keep the interrupted state in the frame */
    if (have_fpu) f.uc.sc.fpstate = fp;
    if (copy_to_user((void *)sp, &f, sizeof(f)) != 0 ||
        (have_fpu && copy_to_user((void *)fp, fpu_area(p), FPU_AREA_SIZE) != 0))
        process_exit(SIGSEGV);                  /* no usable stack: Linux forces SIGSEGV */

    p->sig_blocked |= (act.mask | ((act.flags & SA_NODEFER) ? 0 : SIGBIT(sig))) & ~UNBLOCKABLE;
    if (act.flags & SA_RESETHAND) signal_action_set(p, sig, &(struct sigact){0});
    regs->rip = act.handler;
    regs->rsp = sp;
    regs->rdi = sig;
    regs->rsi = sp + offsetof(struct rt_sigframe, info);
    regs->rdx = sp + offsetof(struct rt_sigframe, uc);
    regs->rax = 0;
    regs->rflags &= ~(uint64_t)EFLAGS_ENTRY;
    return true;
}

/* The frame is the user's to forge. Whatever it says, the return goes to ring 3 with the user selectors, the flags a
 * program may set and addresses the CPU accepts: iretq on anything else faults in the kernel. A frame that cannot
 * be taken as it is ends the process with SIGSEGV, as a corrupt frame does on Linux. */
long sc_rt_sigreturn(void) {
    pcb_t *ps = get_current_process();
    isr_frame_t *regs = user_regs();
    struct rt_sigframe f;
    uint8_t fx[FPU_AREA_SIZE] __attribute__((aligned(16)));
    uintptr_t frame = regs->rsp - 8;            /* the handler's ret popped pretcode */
    const struct sigcontext *sc = &f.uc.sc;

    if (copy_from_user(&f, (const void *)frame, sizeof(f)) != 0) process_exit(SIGSEGV);
    if (sc->rip >= USER_SPACE_MAX || sc->rsp > USER_SPACE_MAX) process_exit(SIGSEGV);
    if (sc->fpstate && (copy_from_user(fx, (const void *)sc->fpstate, sizeof(fx)) != 0 || !fpu_restore_current(fx)))
        process_exit(SIGSEGV);

    regs->r8 = sc->r8; regs->r9 = sc->r9; regs->r10 = sc->r10; regs->r11 = sc->r11;
    regs->r12 = sc->r12; regs->r13 = sc->r13; regs->r14 = sc->r14; regs->r15 = sc->r15;
    regs->rdi = sc->rdi; regs->rsi = sc->rsi; regs->rbp = sc->rbp; regs->rbx = sc->rbx;
    regs->rdx = sc->rdx; regs->rax = sc->rax; regs->rcx = sc->rcx;
    regs->rip = sc->rip;
    regs->rsp = sc->rsp;
    regs->cs = GDT_USER_CODE_SELECTOR;
    regs->ss = GDT_USER_DATA_SELECTOR;
    regs->rflags = (sc->eflags & EFLAGS_USER) | EFLAGS_IF | 0x2;
    ps->sig_blocked = f.uc.sigmask & ~UNBLOCKABLE;
    return regs->rax;                           /* the dispatcher stores this back into rax */
}

//============================================================================
// Waiting for signals: pause, sigsuspend, sigpending, sigtimedwait
//============================================================================

static drv_waitq_t g_signal_sleepers;       /* nobody wakes it: a signal ends the wait */

long sc_pause(void) {
    uintptr_t f = local_irq_save();
    int rc = 0;

    while (!rc) rc = drv_wait(&g_signal_sleepers);
    local_irq_restore(f);
    return rc;
}

long sc_rt_sigsuspend(uintptr_t uset, size_t size) {
    long rc = signal_mask_swap(uset, size);

    return rc ? rc : sc_pause();            /* the old mask comes back when a handler returns or the call ends */
}

long sc_rt_sigpending(uintptr_t uset, size_t size) {
    pcb_t *p = get_current_process();
    uint64_t set = (p->pending_signals | p->tg->shared_pending) & p->sig_blocked;

    if (size != KSIGSET_SIZE) return -EINVAL;
    return copy_to_user((void *)uset, &set, sizeof(set)) ? -EFAULT : 0;
}

long sc_rt_sigtimedwait(uintptr_t uset, uintptr_t uinfo, uintptr_t uts, size_t size) {
    pcb_t *p = get_current_process();
    uint64_t set, saved = p->sig_blocked;
    struct linux_timespec ts;
    int32_t timeout_ms = -1;
    long sig = 0;

    if (size != KSIGSET_SIZE) return -EINVAL;
    if (copy_from_user(&set, (const void *)uset, sizeof(set)) != 0) return -EFAULT;
    set &= ~UNBLOCKABLE;
    if (uts) {
        if (copy_from_user(&ts, (const void *)uts, sizeof(ts)) != 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= 1000000000) return -EINVAL;
        uint64_t ms = ((uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec + 999999) / 1000000;
        timeout_ms = ms > 0x7fffffff ? -1 : (int32_t)ms;
    }
    uintptr_t f = local_irq_save();
    p->sig_waiting = set;
    p->sig_blocked &= ~set;                 /* the waited-for signals must wake this thread, so they count as unblocked meanwhile */
    uint64_t deadline = timeout_ms > 0 ? timer_uptime_ms() + (uint32_t)timeout_ms : 0;
    for (;;) {
        uint64_t ready = signal_ready(p);
        uint64_t mine = ready & set;
        while (mine) {
            int s = __builtin_ctzll(mine) + 1;
            mine &= mine - 1;
            if (signal_claim(p, s)) { sig = s; break; }
        }
        if (sig) break;
        if (ready & ~set) { sig = -EINTR; break; }          /* another signal wants delivery */
        if (timeout_ms == 0 || (deadline && timer_uptime_ms() >= deadline)) { sig = -EAGAIN; break; }
        int rc = deadline ? drv_wait_timeout(&g_signal_sleepers, (uint32_t)(deadline - timer_uptime_ms())) : drv_wait(&g_signal_sleepers);
        if (rc && rc != -EINTR) { sig = rc; break; }       /* -EINTR: a signal arrived, look at it above */
    }
    p->sig_blocked = saved;
    p->sig_waiting = 0;
    local_irq_restore(f);
    if (sig > 0 && uinfo) {
        uint8_t info[128] = { 0 };
        *(int32_t *)info = (int32_t)sig;
        *(int32_t *)(info + 8) = p->sig_claimed.code;
        *(uint32_t *)(info + 16) = p->sig_claimed.pid;
        if (copy_to_user((void *)uinfo, info, sizeof(info)) != 0) return -EFAULT;
    }
    return sig;
}
