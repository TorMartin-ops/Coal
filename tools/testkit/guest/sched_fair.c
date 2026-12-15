/* Fair share against a fork/exit storm: one CPU-bound thread first runs alone (so it is the one with the most CPU time behind it), then three
 * threads fork and reap children without pause. In every stretch of 300 ms of the storm (three consecutive 100 ms windows) the CPU-bound
 * thread must get a fair part of the CPU: with 4 runnable threads on one CPU 75 ms, the test asks for 30 ms. A thread that stays ineligible
 * in the run queue (its virtual runtime never passed by the average, because exiting children take their time with them) would fail it.
 * Every single window of 100 ms must give it 10 ms as well. That check was dropped once: on the debug kernel a fork of this process
 * kept interrupts off for its whole page-table copy (36 ms measured by /proc/schedlat), so a fork and a child exit could fill one
 * window. The copy now lets other tasks run every couple of milliseconds (dup_mm). With the argument `big` the process first
 * touches BIG_MB of memory, so every fork copies thousands of page table entries: that is the case the preemption points are for
 * (/proc/schedlat is printed when a check fails). */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define WINDOW_NS  100000000L
#define ALONE_S    2
#define STORM_S    6
#define SPAN       3                  /* windows per checked stretch */
#define MIN_NS     30000000L          /* CPU the hog must get in each stretch of SPAN windows */
#define MIN1_NS    10000000L          /* and in every single window */
#define BIG_MB     24

static volatile int g_stop;
static volatile long g_forks;

static long ns_of(clockid_t c) {
    struct timespec ts;

    clock_gettime(c, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static void *forker(void *arg) {
    (void)arg;
    while (!g_stop) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        if (p > 0) { waitpid(p, 0, 0); __atomic_fetch_add(&g_forks, 1, __ATOMIC_RELAXED); }
        else sched_yield();
    }
    return 0;
}

/* Spins for `seconds`; with `check`, records the CPU it got in every window of WINDOW_NS and returns the number of stretches of SPAN
 * consecutive windows in which it got less than MIN_NS, the worst stretch in *worst. */
#define MAXWIN 128
static long g_win_cpu[MAXWIN], g_win_all[MAXWIN];
static int g_win_cpuid[MAXWIN], g_nwin, g_bad1;
static long g_worst1 = WINDOW_NS;

static int spin(int seconds, int check, long *worst) {
    long wall0 = ns_of(CLOCK_MONOTONIC), cpu0 = ns_of(CLOCK_THREAD_CPUTIME_ID), end = wall0 + seconds * 1000000000L;
    long all0 = ns_of(CLOCK_PROCESS_CPUTIME_ID);
    int bad = 0;

    *worst = SPAN * WINDOW_NS;
    while (wall0 < end) {
        long wall = ns_of(CLOCK_MONOTONIC);

        if (wall - wall0 >= WINDOW_NS) {
            long cpu = ns_of(CLOCK_THREAD_CPUTIME_ID);

            if (check && g_nwin < MAXWIN) {
                long all = ns_of(CLOCK_PROCESS_CPUTIME_ID);

                g_win_cpu[g_nwin] = cpu - cpu0;
                g_win_all[g_nwin] = all - all0;
                g_win_cpuid[g_nwin++] = sched_getcpu();
                all0 = all;
            }
            wall0 = wall;
            cpu0 = cpu;
        }
    }
    for (int i = 0; check && i < g_nwin; i++) {
        if (g_win_cpu[i] < g_worst1) g_worst1 = g_win_cpu[i];
        if (g_win_cpu[i] < MIN1_NS) g_bad1++;
    }
    for (int i = 0; check && i + SPAN <= g_nwin; i++) {
        long got = 0;

        for (int k = 0; k < SPAN; k++) got += g_win_cpu[i + k];
        if (got < *worst) *worst = got;
        if (got < MIN_NS) bad++;
    }
    return bad;
}

int main(int argc, char **argv) {
    int share = argc > 1 && !strcmp(argv[1], "share");

    if (argc > 1 && !strcmp(argv[1], "big")) {          /* a big parent: every fork copies its page tables */
        char *m = malloc((size_t)BIG_MB << 20);

        CHECK(m != 0);
        if (m) memset(m, 1, (size_t)BIG_MB << 20);
    }
    pthread_t f[3];
    long worst;
    int bad;

    long a_cpu = ns_of(CLOCK_THREAD_CPUTIME_ID), a_wall = ns_of(CLOCK_MONOTONIC);

    spin(ALONE_S, 0, &worst);
    /* alone on its CPU nothing interrupts it, and its own CPU clock must still show the whole run (it once read 0 for seconds, then jumped) */
    CHECK(ns_of(CLOCK_THREAD_CPUTIME_ID) - a_cpu >= (ns_of(CLOCK_MONOTONIC) - a_wall) * 9 / 10);
    for (int i = 0; i < 3; i++) CHECK(pthread_create(&f[i], 0, forker, 0) == 0);
    long cpu0 = ns_of(CLOCK_THREAD_CPUTIME_ID), wall0 = ns_of(CLOCK_MONOTONIC);

    bad = spin(STORM_S, 1, &worst);
    long share_permille = (ns_of(CLOCK_THREAD_CPUTIME_ID) - cpu0) * 1000 / (ns_of(CLOCK_MONOTONIC) - wall0);

    g_stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(f[i], 0);
    if (bad) printf("sched_fair: %d stretches of 300 ms with less than 30 ms of CPU for the CPU-bound thread (worst %ld us)\n", bad, worst / 1000);
    if (g_bad1) printf("sched_fair: %d windows of 100 ms with less than 10 ms of CPU for the CPU-bound thread (worst %ld us)\n", g_bad1, g_worst1 / 1000);
    if (bad || g_bad1 || share) {           /* debug kernel: the longest section with interrupts off (empty on a release kernel) */
        FILE *f = fopen("/proc/schedlat", "r");
        char line[256];

        while (f && fgets(line, sizeof line, f)) printf("schedlat: %s", line);
        if (f) fclose(f);
    }
    if (share) {
        for (int i = 0; i < g_nwin; i++) printf("sched_fair: window %d: hog %ld ms of 100 on cpu %d, whole process %ld ms\n", i, g_win_cpu[i] / 1000000, g_win_cpuid[i], g_win_all[i] / 1000000);
        FILE *f = fopen("/proc/bklstat", "r");
        char line[256];

        while (f && fgets(line, sizeof line, f)) printf("bklstat: %s", line);
        if (f) fclose(f);
    }
    if (share) printf("sched_fair: the CPU-bound thread got %ld.%ld %% of the CPU (fair share 25 %%), worst 300 ms stretch %ld us of 300000\n", share_permille / 10, share_permille % 10, worst / 1000);
    CHECK(share_permille >= 150);                              /* the average, not only the worst window: 15 % where 25 % is fair */
    CHECK(bad == 0);
    CHECK(g_bad1 == 0);
    CHECK(g_forks > 0);
    CHECK(g_nwin >= SPAN);                                     /* at least one stretch was checked */
    REPORT("sched_fair");
}
