/* SMP torture: threads on every CPU hammer the things that need cross-CPU work: mmap/munmap/mprotect of shared pages (TLB shootdown),
 * a mutex and condition variable (futex wake-ups across CPUs), pipes between threads (wake-up IPIs), fork+wait and thread creation
 * (kernel stacks, reaping). Every thread checks what it reads, so a stale TLB entry or a lost wake-up shows as a failed check or a hang. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define ROUNDS 300

static int ncpu(void) {
    cpu_set_t s;

    CPU_ZERO(&s);
    return sched_getaffinity(0, sizeof(s), &s) ? 1 : CPU_COUNT(&s);
}

static int g_threads;
static volatile int g_bad;
#define BAD(c) do { if (!(c)) __atomic_fetch_add(&g_bad, 1, __ATOMIC_RELAXED); } while (0)

/* Replace, touch and re-protect the pages of a private region with MAP_FIXED (the new pages must read as zero, whatever any CPU still
 * has in its TLB for the old ones). The region is reserved first: another thread's mmap must not be handed the hole meanwhile. */
static void *map_worker(void *arg) {
    long id = (long)arg;
    uint8_t *p = mmap(0, 8 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);

    BAD(p != MAP_FAILED);
    if (p == MAP_FAILED) return 0;
    for (int i = 0; i < ROUNDS; i++) {
        uint8_t *q = mmap(p, 8 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);

        BAD(q == p);
        for (int k = 0; k < 8; k++) BAD(q[k * 4096] == 0 && q[k * 4096 + 4095] == 0);
        for (int k = 0; k < 8; k++) q[k * 4096] = (uint8_t)(id + i + k);
        mprotect(q, 4 * 4096, PROT_READ);
        for (int k = 0; k < 8; k++) BAD(q[k * 4096] == (uint8_t)(id + i + k));
        mprotect(q, 4 * 4096, PROT_READ | PROT_WRITE);
        mprotect(q, 8 * 4096, PROT_NONE);
    }
    munmap(p, 8 * 4096);
    return 0;
}

static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static long g_counter, g_turn;

static void *lock_worker(void *arg) {
    long id = (long)arg;

    for (int i = 0; i < ROUNDS * 4; i++) {
        pthread_mutex_lock(&g_mu);
        long v = g_counter;
        if ((i & 63) == 0) sched_yield();
        g_counter = v + 1;
        pthread_mutex_unlock(&g_mu);
    }
    for (int i = 0; i < ROUNDS / 3; i++) {           /* token ring through a condition variable */
        pthread_mutex_lock(&g_mu);
        while (g_turn % g_threads != id) pthread_cond_wait(&g_cv, &g_mu);
        g_turn++;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    return 0;
}

static int g_pipes[2][2];

static void *pipe_worker(void *arg) {                 /* ping-pong: each byte wakes the other thread, usually on another CPU */
    long id = (long)arg;
    int rd = g_pipes[id][0], wr = g_pipes[1 - id][1];
    uint8_t b = 0;

    if (id == 0) BAD(write(wr, &b, 1) == 1);
    for (int i = 0; i < ROUNDS; i++) {
        BAD(read(rd, &b, 1) == 1);
        BAD(b == (uint8_t)(2 * i + (id ? 0 : 1)));
        b++;
        if (id == 1 || i + 1 < ROUNDS) BAD(write(wr, &b, 1) == 1);
    }
    return 0;
}

static void *child_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS / 6; i++) {
        pid_t p = fork();

        if (p == 0) _exit(i & 0x3f);
        int st = 0;
        pid_t w = waitpid(p, &st, 0);
        int err = errno;

        if (!(w == p && WIFEXITED(st) && WEXITSTATUS(st) == (i & 0x3f)))
            printf("fork_wait: i %d child %d waitpid %d errno %d status %#x (expected exit %d)\n", i, (int)p, (int)w, err, st, i & 0x3f);
        BAD(w == p && WIFEXITED(st) && WEXITSTATUS(st) == (i & 0x3f));
    }
    return 0;
}

static void *noop(void *a) { return a; }

static void *spawn_worker(void *arg) {
    (void)arg;
    for (int i = 0; i < ROUNDS / 6; i++) {
        pthread_t t;

        if (pthread_create(&t, 0, noop, (void *)(long)i)) { BAD(0); continue; }
        void *r = 0;
        pthread_join(t, &r);
        BAD((long)r == i);
    }
    return 0;
}

static void phase(const char *name, void *(*fn)(void *), int n) {
    pthread_t th[32];

    printf("  %s\n", name);
    fflush(stdout);
    g_bad = 0;
    for (long i = 0; i < n; i++) CHECK(pthread_create(&th[i], 0, fn, (void *)i) == 0);
    for (int i = 0; i < n; i++) pthread_join(th[i], 0);
    CHECK(g_bad == 0);
}

int main(int argc, char **argv) {
    int n = ncpu() * 2;

    if (n > 16) n = 16;
    if (n < 2) n = 2;
    g_threads = n;
    printf("thr_torture: %d CPUs, %d threads\n", ncpu(), n);
    if (argc > 1 && !strcmp(argv[1], "fork")) {         /* the fork/wait phase alone, repeated: fails within seconds when it fails */
        for (int r = 0; r < 20; r++) phase("fork_wait", child_worker, n);
        REPORT("thr_torture");
    }
    phase("mmap_munmap", map_worker, n);
    phase("mutex_condvar", lock_worker, n);
    CHECK(g_counter == (long)n * ROUNDS * 4);
    CHECK(g_turn == (long)n * (ROUNDS / 3));
    CHECK(pipe(g_pipes[0]) == 0 && pipe(g_pipes[1]) == 0);
    phase("pipe_pingpong", pipe_worker, 2);
    phase("fork_wait", child_worker, n);
    phase("thread_spawn", spawn_worker, n);
    REPORT("thr_torture");
}
