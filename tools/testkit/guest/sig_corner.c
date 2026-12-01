/* Corner cases of signals that are ignored by default (SIGCHLD): they must stay deliverable when blocked, and must not interrupt
 * system calls when they are not. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

static volatile int g_got;
static void on_chld(int s) { (void)s; g_got++; }

static void child_exit(void) {
    pid_t p = fork();

    if (p == 0) _exit(0);
    waitpid(p, 0, 0);
}

static void test_signalfd(void) {
    sigset_t m;
    struct signalfd_siginfo si;
    int fd;

    sigemptyset(&m);
    sigaddset(&m, SIGCHLD);
    CHECK(sigprocmask(SIG_BLOCK, &m, 0) == 0);
    fd = signalfd(-1, &m, SFD_NONBLOCK);
    CHECK(fd >= 0);
    child_exit();
    CHECK(read(fd, &si, sizeof(si)) == (ssize_t)sizeof(si) && si.ssi_signo == SIGCHLD);   /* blocked SIGCHLD is queued although ignored by default */
    close(fd);
    sigprocmask(SIG_UNBLOCK, &m, 0);
}

static void test_handler_while_pending(void) {
    sigset_t m, old;
    struct sigaction sa;

    sigemptyset(&m);
    sigaddset(&m, SIGCHLD);
    sigprocmask(SIG_BLOCK, &m, &old);
    child_exit();                                      /* pending, blocked */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_chld;
    g_got = 0;
    CHECK(sigaction(SIGCHLD, &sa, 0) == 0);            /* a handler arrives while it is pending */
    sigprocmask(SIG_SETMASK, &old, 0);
    CHECK(g_got == 1);
    sa.sa_handler = SIG_DFL;
    sigaction(SIGCHLD, &sa, 0);
}

static void test_sigtimedwait(void) {
    sigset_t m;
    struct timespec ts = { 2, 0 };

    sigemptyset(&m);
    sigaddset(&m, SIGCHLD);
    sigprocmask(SIG_BLOCK, &m, 0);
    child_exit();
    CHECK(sigtimedwait(&m, 0, &ts) == SIGCHLD);
    sigprocmask(SIG_UNBLOCK, &m, 0);
}

/* SA_NOCLDWAIT (the child reaps itself, waitpid fails with ECHILD) is not implemented by the kernel: no test for it yet. */

static void test_pending_ignored_does_not_interrupt(void) {
    sigset_t m;
    pid_t p, w;
    int st;

    sigemptyset(&m);
    sigaddset(&m, SIGCHLD);
    sigprocmask(SIG_BLOCK, &m, 0);
    child_exit();                                      /* SIGCHLD pending (blocked) ... */
    sigprocmask(SIG_UNBLOCK, &m, 0);                   /* ... unblocked: default action, ignore */
    p = fork();
    if (p == 0) { usleep(20000); _exit(3); }
    w = waitpid(p, &st, 0);                            /* must not return EINTR */
    CHECK(w == p && WIFEXITED(st) && WEXITSTATUS(st) == 3);
}

int main(void) {
    RUN(test_signalfd);
    RUN(test_handler_while_pending);
    RUN(test_sigtimedwait);
    RUN(test_pending_ignored_does_not_interrupt);
    REPORT("sig_corner");
}
