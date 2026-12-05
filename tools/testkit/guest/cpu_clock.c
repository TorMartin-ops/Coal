/* A lone thread's CPU accounting is exact without scheduling events (the kernel is tickless): the thread and process CPU clocks and getrusage
 * advance with the thread's run, and RLIMIT_CPU sends SIGXCPU on time. (Not covered: ITIMER_VIRTUAL/ITIMER_PROF and times() are not
 * implemented.) */
#define _GNU_SOURCE
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/resource.h>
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

static void on_xcpu(int sig) { (void)sig; g_xcpu = 1; }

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
    struct rlimit rl = { 1, 3 };

    sigaction(SIGXCPU, &sa, 0);
    CHECK(setrlimit(RLIMIT_CPU, &rl) == 0);
    long used = ns_of(CLOCK_PROCESS_CPUTIME_ID), start = ns_of(CLOCK_MONOTONIC);

    while (!g_xcpu && ns_of(CLOCK_MONOTONIC) - start < 4000000000L) { }
    long at = ns_of(CLOCK_MONOTONIC) - start;

    CHECK(g_xcpu);
    /* the soft limit counts the CPU time of the process so far (about 0.3 s are used already): SIGXCPU is due after about 0.7 s more */
    CHECK(at > 400000000L && at < 1500000000L);
    (void)used;
    REPORT("cpu_clock");
}
