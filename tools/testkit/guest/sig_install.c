/* A signal that arrives while another thread installs its handler is handled or ignored, never half of each.
 *
 * sigaction() stored the four words of a signal's action (handler, flags, restorer, mask) one after the other with interrupts
 * on, and the table is shared by the threads of a process. A clock event between the stores ended the caller's time slice;
 * a signal delivered to another thread then found the new handler with the old flags and restorer. For a first handler the
 * old flags are 0: no SA_RESTORER, and the kernel killed the process with SIGSEGV, as it does for an action without one.
 *
 * In a child process one thread sets SIGUSR1 to "ignore, no flags" (what a new process starts with) and to a handler, in a
 * burst longer than a time slice, while a second thread keeps sending itself SIGUSR1. A delay before each burst, one
 * instruction longer every round, moves the slice end over every instruction of the burst. Each signal must be ignored or
 * reach the handler; the child must not die. Deterministic on one CPU under icount. */
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define SPAN     2048           /* instructions the delay sweeps over: more than the two sigaction calls take */
#define BURST_US 3500           /* longer than the longest time slice (3 ms) */
#define SA_RESTORER_FLAG 0x04000000ul

struct kact { void (*handler)(int); unsigned long flags; void (*restorer)(void); unsigned long mask; };   /* the kernel's struct sigaction */

void restorer(void);
__asm__(".text\n.globl restorer\n.type restorer,@function\nrestorer:\n\tmov $15, %eax\n\tsyscall\n");      /* rt_sigreturn */

static volatile long g_handled;
static volatile int g_stop;

static void on_usr1(int sig) { (void)sig; g_handled++; }

static long mono_us(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

static void delay(unsigned long n) {                /* exactly 2 * (n / 2) + (n & 1) instructions more for n than for 0 */
    unsigned long pairs = n / 2;

    if (n & 1) __asm__ volatile("nop");
    if (pairs) __asm__ volatile("1: dec %0; jnz 1b" : "+r"(pairs) : : "cc");
}

static void *sender(void *arg) {
    long tid = syscall(SYS_gettid), pid = getpid();

    (void)arg;
    while (!g_stop) syscall(SYS_tgkill, pid, tid, SIGUSR1);
    return 0;
}

static void install(int handle) {
    struct kact a = { handle ? on_usr1 : (void (*)(int))SIG_IGN, handle ? SA_RESTORER_FLAG : 0, handle ? restorer : 0, 0 };

    syscall(SYS_rt_sigaction, SIGUSR1, &a, 0, 8);
}

static int child(long rounds) {
    pthread_t t;
    unsigned burst;
    long t0;

    install(0);
    if (pthread_create(&t, 0, sender, 0)) return 2;
    t0 = mono_us();
    for (int i = 0; i < 128; i++) { install(1); install(0); }
    t0 = mono_us() - t0;
    burst = (unsigned)(128L * BURST_US / (t0 > 0 ? t0 : 1)) + 1;
    if (burst > 50000) burst = 50000;
    for (long r = 0; r < rounds; r++) {
        delay((unsigned long)(r % SPAN));
        for (unsigned i = 0; i < burst; i++) { install(1); install(0); }
    }
    g_stop = 1;
    pthread_join(t, 0);
    return g_handled > 0 ? 0 : 3;                   /* some signals met the handler, so both states were delivered in */
}

int main(int argc, char **argv) {
    long rounds = argc > 1 ? atol(argv[1]) : SPAN;
    int status = 0;
    pid_t kid = fork();

    CHECK(kid >= 0);
    if (kid == 0) _exit(child(rounds));
    CHECK(waitpid(kid, &status, 0) == kid);
    if (WIFSIGNALED(status)) printf("sig_install: the process was killed by signal %d while a handler was being installed\n", WTERMSIG(status));
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    REPORT("sig_install");
}
