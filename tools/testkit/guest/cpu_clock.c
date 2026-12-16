/* A lone thread's CPU accounting is exact without scheduling events (the kernel is tickless): the thread and process CPU clocks and getrusage
 * advance with the thread's run, and RLIMIT_CPU sends SIGXCPU on time. (Not covered: ITIMER_VIRTUAL/ITIMER_PROF and times() are not
 * implemented.)
 * The limit's signal repeats every second of CPU time. Another timer that fires on the thread's CPU in between must not delay it:
 * the kernel armed the limit's clock event again from an account that lacked the time just run, so the next SIGXCPU came late by
 * the time since the last charge (up to a second at 4 CPUs, where an unrelated timer fires on the CPU without a task switch). */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

static volatile sig_atomic_t g_xcpu;

static long ns_of(clockid_t c) {
    struct timespec ts;

    clock_gettime(c, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static long rusage_ns(int who) {
    struct rusage ru;

    getrusage(who, &ru);
    return (ru.ru_utime.tv_sec + ru.ru_stime.tv_sec) * 1000000000L + (ru.ru_utime.tv_usec + ru.ru_stime.tv_usec) * 1000L;
}

static volatile sig_atomic_t g_alrm;

static void on_xcpu(int sig) { (void)sig; g_xcpu = 1; }
static void on_alrm(int sig) { (void)sig; g_alrm = 1; }

int main(void) {
    long w0 = ns_of(CLOCK_MONOTONIC), t0 = ns_of(CLOCK_THREAD_CPUTIME_ID), p0 = ns_of(CLOCK_PROCESS_CPUTIME_ID);
    long r0 = rusage_ns(RUSAGE_SELF), h0 = rusage_ns(RUSAGE_THREAD);

    while (ns_of(CLOCK_MONOTONIC) - w0 < 300000000L) { }       /* 300 ms of spinning, no system call that could schedule */
    long wall = ns_of(CLOCK_MONOTONIC) - w0;

    CHECK(ns_of(CLOCK_THREAD_CPUTIME_ID) - t0 >= wall * 9 / 10);
    CHECK(ns_of(CLOCK_PROCESS_CPUTIME_ID) - p0 >= wall * 9 / 10);
    CHECK(rusage_ns(RUSAGE_SELF) - r0 >= wall * 9 / 10);
    CHECK(rusage_ns(RUSAGE_THREAD) - h0 >= wall * 9 / 10);

    struct sigaction sa = { .sa_handler = on_xcpu };
    long used = ns_of(CLOCK_PROCESS_CPUTIME_ID);
    /* limits relative to the CPU time the process has used so far: a slow kernel (the debug one, with glibc's start-up) has used seconds already */
    rlim_t soft = (rlim_t)(used / 1000000000L) + 2;
    struct rlimit rl = { soft, soft + 4 };

    sigaction(SIGXCPU, &sa, 0);
    CHECK(setrlimit(RLIMIT_CPU, &rl) == 0);
    long start = ns_of(CLOCK_MONOTONIC), due = (long)soft * 1000000000L - used;

    while (!g_xcpu && ns_of(CLOCK_MONOTONIC) - start < due + 3000000000L) { }
    long at = ns_of(CLOCK_MONOTONIC) - start;

    CHECK(g_xcpu);
    CHECK(at > due - 100000000L && at < due + 1000000000L);     /* SIGXCPU when the soft limit is reached: not seconds late, not early */

    /* the next one, a second of CPU time later, with a timer of the process's own firing 700 ms into that second */
    struct sigaction sb = { .sa_handler = on_alrm };
    struct itimerval it = { { 0, 0 }, { 0, 700000 } };
    long again = ns_of(CLOCK_MONOTONIC);

    g_xcpu = 0;
    sigaction(SIGALRM, &sb, 0);
    CHECK(setitimer(ITIMER_REAL, &it, 0) == 0);
    while (!g_xcpu && ns_of(CLOCK_MONOTONIC) - again < 2500000000L) { }
    long gap = ns_of(CLOCK_MONOTONIC) - again;

    CHECK(g_alrm && g_xcpu);
    CHECK(gap > 900000000L && gap < 1300000000L);              /* a second after the first, whatever else fired meanwhile */
    REPORT("cpu_clock");
}
