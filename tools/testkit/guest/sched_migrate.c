/* A task that is switched out by a clock event in the middle of a system call, and resumes on another CPU, must not take the
 * run queue lock of the CPU it left. sched_yield and a read of the thread's own CPU clock lock "this CPU's" run queue; when the
 * CPU was read before interrupts were off, a preemption plus a steal in between made the task lock the old CPU's queue and
 * unlock its new CPU's one: the old queue stayed locked and every CPU ended up spinning (seen with thr_torture, debug kernel, 4 CPUs).
 * Here: more busy threads than CPUs that make those calls between stretches of work, so the slice timer preempts some of them in
 * the kernel, plus threads that sleep briefly, so CPUs go idle and steal the preempted ones. Each thread must finish its rounds. (The debug kernel also panics at once
 * when a CPU unlocks a run queue it does not hold.) */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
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

int main(void) {
    cpu_set_t s;
    int ncpu, ny, nn;
    pthread_t th[64];

    CPU_ZERO(&s);
    ncpu = sched_getaffinity(0, sizeof(s), &s) ? 1 : CPU_COUNT(&s);
    ny = ncpu * 2 > 24 ? 24 : ncpu * 2;
    nn = ncpu > 8 ? 8 : ncpu;
    printf("sched_migrate: %d CPUs, %d yielders, %d nappers, %d s\n", ncpu, ny, nn, RUN_S);
    for (long i = 0; i < ny + nn; i++) CHECK(pthread_create(&th[i], 0, i < ny ? yielder : napper, (void *)i) == 0);
    long end = now_ns(CLOCK_MONOTONIC) + RUN_S * 1000000000L;
    while (now_ns(CLOCK_MONOTONIC) < end) sleep(1);
    g_stop = 1;
    for (int i = 0; i < ny + nn; i++) pthread_join(th[i], 0);
    int idle = 0;
    for (int i = 0; i < ny + nn; i++) idle += g_rounds[i] == 0;
    CHECK(idle == 0);                                          /* every thread got to run */
    REPORT("sched_migrate");
}
