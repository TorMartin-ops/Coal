/* A signal sent while a thread is switched out on its way out of a system call is delivered on that way out.
 *
 * syscall_dispatch() (kernel/cpu/syscall.c) looked for pending signals with interrupts on; the entry code then switched tasks
 * if a reschedule was due and returned to user mode. A clock event that ended the slice after the look, or the switch the entry
 * code made, let another thread run and send a signal; the first thread then went back to user mode with it pending, until its
 * next entry to the kernel: a later clock event, or never, if it made no system call and nothing else was runnable.
 *
 * One thread (the sender) waits for a round to begin, sends SIGUSR1 to the main thread and blocks on a futex until the main
 * thread has seen the handler run. The main thread starts a round, waits a delay that grows by one instruction a round and calls
 * getpid() until the sender has sent. On one CPU the sender only runs while the main thread is switched out (its slice ends),
 * and finishes before the main thread runs again, so whichever instruction of the getpid() loop the switch fell on, the handler
 * must have run by the time the main thread looks, right after the loop: every way back to user mode (an interrupt's, the system
 * call's) delivers a pending signal first. The delay moves the slice end over every instruction of the loop (about 236 calls a
 * round, 200 instructions each). Deterministic on one CPU under icount. With more CPUs the sender runs beside the main thread,
 * which can see the round's mark before the signal is sent; the count of such rounds is printed, not checked. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "check.h"

#define FUTEX_WAIT 0
#define FUTEX_WAKE 1
#define SPAN  2048              /* instructions the delay sweeps over: more than one getpid() round trip */
#define SPIN  (1L << 20)        /* iterations of a user-mode wait for a late signal (a few million instructions) */

static volatile long g_round = -1, g_sent = -1, g_got = -1, g_ack = -1;
static volatile int g_stop;
static long g_main_tid;

static void on_usr1(int sig) { (void)sig; g_got = g_round; }

static void delay(unsigned long n) {                /* exactly 2 * (n / 2) + (n & 1) instructions more for n than for 0 */
    unsigned long pairs = n / 2;

    if (n & 1) __asm__ volatile("nop");
    if (pairs) __asm__ volatile("1: dec %0; jnz 1b" : "+r"(pairs) : : "cc");
}

static void futex_wait(volatile long *addr, long val) { syscall(SYS_futex, addr, FUTEX_WAIT, (int)val, 0, 0, 0); }
static void futex_wake(volatile long *addr) { syscall(SYS_futex, addr, FUTEX_WAKE, 1, 0, 0, 0); }

static void *sender(void *arg) {
    long pid = getpid();

    (void)arg;
    for (long r = 0; !g_stop; r++) {
        while (g_round < r && !g_stop) { }          /* user mode: on one CPU this only runs when the main thread's slice ends */
        if (g_stop) break;
        syscall(SYS_tgkill, pid, g_main_tid, SIGUSR1);
        g_sent = r;                                 /* after the signal is pending: a switch between the two cannot fake a late one */
        /* Blocked: the main thread runs alone. The value waited on is the one compared: read a second time for the call, it can
         * already be r, and the wait for r to change then sleeps through the only wake-up. */
        for (long seen; (seen = g_ack) < r && !g_stop; ) futex_wait(&g_ack, seen);
    }
    return 0;
}

int main(int argc, char **argv) {
    long rounds = argc > 1 ? atol(argv[1]) : SPAN, late = 0, cpus = sysconf(_SC_NPROCESSORS_ONLN);
    struct sigaction sa = { 0 };
    pthread_t t;

    sa.sa_handler = on_usr1;
    CHECK(sigaction(SIGUSR1, &sa, 0) == 0);
    g_main_tid = syscall(SYS_gettid);
    CHECK(pthread_create(&t, 0, sender, 0) == 0);
    for (long r = 0; r < rounds; r++) {
        long i;

        g_round = r;
        delay((unsigned long)(r % SPAN));
        while (g_sent < r) getpid();
        if (g_got != r) {                           /* the sender has sent: the way back to user mode should have delivered it */
            if (cpus == 1 && late < 4)
                printf("sig_exit: round %ld (delay %ld): back in user mode with the signal still pending\n", r, r % SPAN);
            late++;
            for (i = 0; i < SPIN && g_got != r; i++) __asm__ volatile("" ::: "memory");     /* a later clock event delivers it */
            while (g_got != r) getpid();            /* or a system call */
        }
        g_ack = r;
        futex_wake(&g_ack);
    }
    g_stop = 1;
    g_ack = rounds;
    futex_wake(&g_ack);
    pthread_join(t, 0);
    if (cpus == 1) {
        if (late) printf("sig_exit: %ld of %ld rounds were back in user mode with the signal pending\n", late, rounds);
        CHECK(late == 0);
    } else {
        printf("sig_exit: %ld CPUs, %ld of %ld rounds saw the mark before the signal\n", cpus, late, rounds);
    }
    REPORT("sig_exit");
}
