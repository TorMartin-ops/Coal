/* SMP: with N CPUs, N busy threads must run on N different CPUs at once. Needs the guest to report its CPUs through
 * sched_getaffinity and sched_getcpu (vDSO getcpu); on one CPU only the trivial checks run. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <time.h>
#include "check.h"

static volatile uint64_t g_sink;
static volatile uint32_t g_seen;               /* bit per CPU a worker has been seen on */
static uint64_t g_iters;

static double now(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint64_t work(uint64_t iters, int record) {
    uint64_t x = 88172645463325252ull;

    for (uint64_t i = 0; i < iters; i++) {
        x ^= x << 13; x ^= x >> 7; x ^= x << 17;
        if (record && (i & 0xFFFF) == 0) {
            int c = sched_getcpu();

            if (c >= 0 && c < 32) __atomic_fetch_or(&g_seen, 1u << c, __ATOMIC_RELAXED);
        }
    }
    return x;
}

static void *worker(void *arg) {
    (void)arg;
    g_sink = work(g_iters, 1);
    return 0;
}

static int ncpus(void) {
    cpu_set_t set;

    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set)) return -1;
    return CPU_COUNT(&set);
}

int main(int argc, char **argv) {
    (void)argv;
    int n = ncpus();
    double t0, one, many;
    pthread_t th[16];

    printf("thr_smp: %d CPUs\n", n);
    CHECK(n >= 1);
    CHECK(sched_getcpu() >= 0 && sched_getcpu() < (n > 0 ? n : 1));
    if (n > 16) n = 16;
    if (n > 1) {
        uint64_t k = 1 << 20;

        do {                                          /* about 0.3 s of work for one thread */
            k *= 2;
            t0 = now();
            work(k, 0);
            one = now() - t0;
        } while (one < 0.3);
        g_iters = k;
        g_seen = 0;
        t0 = now();
        for (int i = 0; i < n; i++) CHECK(pthread_create(&th[i], 0, worker, 0) == 0);
        for (int i = 0; i < n; i++) pthread_join(th[i], 0);
        many = now() - t0;
        printf("thr_smp: one thread %.3f s, %d threads %.3f s, CPUs seen %#x\n", one, n, many, (unsigned)g_seen);
        CHECK(__builtin_popcount(g_seen) == n);       /* every CPU ran one of the busy threads */
        if (argc > 1) CHECK(many < 0.7 * n * one);    /* "strict": serial would take n * one; off by default, a loaded host (MTTCG needs a core per CPU) says nothing */
    }
    REPORT("thr_smp");
}
