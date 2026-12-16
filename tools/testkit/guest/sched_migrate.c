/* A task that is switched out by a clock event in the middle of a system call, and resumes on another CPU, must not take the
 * run queue lock of the CPU it left. sched_yield and a read of the thread's own CPU clock lock "this CPU's" run queue; when the
 * CPU was read before interrupts were off, a preemption plus a steal in between made the task lock the old CPU's queue and
 * unlock its new CPU's one: the old queue stayed locked and every CPU ended up spinning (seen with thr_torture, debug kernel, 4 CPUs).
 * Here: more busy threads than CPUs that make those calls between stretches of work, so the slice timer preempts some of them in
 * the kernel, plus threads that sleep briefly, so CPUs go idle and steal the preempted ones. Each thread must finish its rounds. (The debug kernel also panics at once
 * when a CPU unlocks a run queue it does not hold.)
 *
 * The same holds for everything else a task reads of "its" CPU. The kernel's test hook (reboot COAL_REBOOT_CMD_CPUCHECK) keeps the
 * caller in the kernel with interrupts on, yielding, and checks at every step that the big kernel lock's per-CPU flag and the
 * per-CPU pointer are those of the CPU it is on now. Seen: mutex_lock tested the flag through a pointer loaded before a call in
 * which the task was switched out; resumed on another CPU it found the flag of the CPU it had left clear and the debug kernel
 * panicked with "big kernel lock not held" (fork, 4 CPUs). The checkers must change CPU inside the hook for the test to mean
 * anything, so with more than one CPU that is checked too. `sched_migrate count` prints how often they did. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define RUN_S 8

static volatile int g_stop;
static long g_rounds[64];

static long now_ns(clockid_t c) {
    struct timespec ts;

    clock_gettime(c, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static void *yielder(void *arg) {
    long id = (long)arg, n = 0;
    struct rusage ru;

    while (!g_stop) {                                  /* busy between the calls, so the slice timer catches some of them in the kernel */
        for (volatile long i = 0; i < 2000 + (n * 7919 + id * 104729) % 30000; i++) {}
        switch (n % 3) {
        case 0: sched_yield(); break;
        case 1: now_ns(CLOCK_THREAD_CPUTIME_ID); now_ns(CLOCK_PROCESS_CPUTIME_ID); break;
        default: getrusage(RUSAGE_THREAD, &ru); break;
        }
        if ((n & 3) == 3) { struct timespec ts = { 0, 1000000 }; nanosleep(&ts, 0); }   /* CPUs fall idle now and then and steal */
        n++;
    }
    g_rounds[id] = n;
    return 0;
}

#define CMD_CPUCHECK   0x57A11D10u
#define CPUCHECK_MOVES 0xFFFFF
#define CPUCHECK_BKL   0x100000         /* the lock's flag read clear by a task that holds the lock */
#define CPUCHECK_PTR   0x200000         /* the per-CPU pointer was another CPU's */
static long g_moves[64], g_stale[64];
static volatile int g_no_hook;          /* not this kernel (the sources also run on a Linux host), or not root */

static void *checker(void *arg) {
    long id = (long)arg, n = 0;

    while (!g_stop && !g_no_hook) {
        long r = syscall(SYS_reboot, 0xfee1dead, 20, CMD_CPUCHECK, 0);     /* 20 ms in the kernel */

        if (r < 0) { g_no_hook = 1; break; }
        g_moves[id] += r & CPUCHECK_MOVES;
        g_stale[id] |= r & (CPUCHECK_BKL | CPUCHECK_PTR);
        n++;
    }
    g_rounds[id] = n + g_no_hook;
    return 0;
}

static void *napper(void *arg) {
    long id = (long)arg, n = 0;
    struct timespec ts = { 0, 200000 };

    while (!g_stop) {
        nanosleep(&ts, 0);
        for (volatile int i = 0; i < 20000; i++) {}
        n++;
    }
    g_rounds[id] = n;
    return 0;
}

int main(int argc, char **argv) {
    cpu_set_t s;
    int ncpu, ny, nn, nc;
    pthread_t th[64];

    CPU_ZERO(&s);
    ncpu = sched_getaffinity(0, sizeof(s), &s) ? 1 : CPU_COUNT(&s);
    ny = ncpu * 2 > 24 ? 24 : ncpu * 2;
    nn = ncpu > 8 ? 8 : ncpu;
    nc = ncpu + 2 > 18 ? 18 : ncpu + 2;         /* more than CPUs: one always waits in the kernel for an idle CPU to take it */
    printf("sched_migrate: %d CPUs, %d yielders, %d nappers, %d checkers, %d s\n", ncpu, ny, nn, nc, RUN_S);
    for (long i = 0; i < ny + nn + nc; i++) CHECK(pthread_create(&th[i], 0, i < ny ? yielder : i < ny + nn ? napper : checker, (void *)i) == 0);
    long end = now_ns(CLOCK_MONOTONIC) + RUN_S * 1000000000L;
    while (now_ns(CLOCK_MONOTONIC) < end) sleep(1);
    g_stop = 1;
    for (int i = 0; i < ny + nn + nc; i++) pthread_join(th[i], 0);
    int idle = 0;
    long moves = 0, stale = 0;
    for (int i = 0; i < ny + nn + nc; i++) { idle += g_rounds[i] == 0; moves += g_moves[i]; stale |= g_stale[i]; }
    CHECK(idle == 0);                                          /* every thread got to run */
    CHECK(!(stale & CPUCHECK_BKL));                            /* a task in the kernel sees the lock held on whichever CPU it runs */
    CHECK(!(stale & CPUCHECK_PTR));                            /* and with interrupts off "this CPU" is the one it is on */
    CHECK(g_no_hook || ncpu == 1 || moves > 0);                /* the checkers did change CPU inside the kernel */
    if (argc > 1 && !strcmp(argv[1], "count"))
        printf("sched_migrate: hook %s, %ld CPU changes inside the kernel, stale %#lx\n", g_no_hook ? "absent" : "present", moves, stale);
    REPORT("sched_migrate");
}
