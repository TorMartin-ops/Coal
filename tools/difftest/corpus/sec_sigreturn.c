/* Security: rt_sigreturn with a frame the program edited. A SIGUSR1 handler changes the saved context and returns;
 * each case runs in a child and reports how it ended. Linux forces SIGSEGV for addresses the CPU would reject and for
 * an FXSAVE image with reserved MXCSR bits, and masks RFLAGS to the user-settable bits. A forged code selector makes
 * Linux fault (it keeps cs|3); Coal forces the user selectors instead, a listed divergence (case 3). */
#include "trace.h"
#include <sys/wait.h>
#include <ucontext.h>

static volatile int mode;
static const unsigned long kernel_rip = 0xffffffff80100000ul, noncanon = 0x0000800000000000ul;

static void on_usr1(int sig, siginfo_t *si, void *vuc) {
    ucontext_t *uc = vuc;
    greg_t *g = uc->uc_mcontext.gregs;
    (void)sig; (void)si;
    switch (mode) {
    case 1: g[REG_RIP] = noncanon; break;
    case 2: g[REG_RIP] = kernel_rip; break;
    case 3: g[REG_CSGSFS] = 0x0008; break;                       /* kernel code selector in the cs slot */
    case 4: g[REG_EFL] |= 0x3000 | 0x4000 | 0x20000; break;      /* IOPL 3, NT, VM */
    case 5: uc->uc_mcontext.fpregs->mxcsr = 0xffffffffu; break;
    case 6: uc->uc_mcontext.fpregs->mxcsr = 0x1f80 | 0x2000; break;       /* round toward zero: a legal change */
    }
}

static void child(int m) {
    struct sigaction sa = { .sa_sigaction = on_usr1, .sa_flags = SA_SIGINFO };
    unsigned mx;
    unsigned long fl;

    sigaction(SIGUSR1, &sa, 0);
    mode = m;
    K(SYS_kill, K(SYS_getpid), SIGUSR1);
    __asm__ volatile("pushfq; pop %0" : "=r"(fl));
    __asm__ volatile("stmxcsr %0" : "=m"(mx));
    NOTE("case %d: resumed iopl=%lu nt=%lu vm=%lu mxcsr=%s", m, (fl >> 12) & 3, (fl >> 14) & 1, (fl >> 17) & 1,
         mx == (0x1f80 | 0x2000) ? "changed" : mx == 0x1f80 ? "default" : "other");
    K(SYS_exit_group, 0);
}

int main(void) {
    init();
    for (int m = 0; m <= 6; m++) {
        long c = K(SYS_fork);
        if (c == 0) child(m);
        int st = 0;
        K(SYS_wait4, c, &st, 0, 0);
        NOTE("case %d: %s %d", m, WIFSIGNALED(st) ? "signal" : "exit", WIFSIGNALED(st) ? WTERMSIG(st) : WEXITSTATUS(st));
    }
    return 0;
}
