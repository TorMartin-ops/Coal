/* Futex waits and wake-ups while siblings fork: every fork makes the process's pages copy-on-write, so a waiter's futex word
 * (a musl condition variable keeps one per waiter, on the waiter's stack) can move to a new frame between the kernel looking it
 * up and reading it. A waiter that read the old frame slept through its wake-up (dump_live hung at --smp 2). Two threads hand a
 * token back and forth through a condition variable while two others fork; every hand-off must happen. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define ROUNDS 3000

static volatile int g_stop;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static long g_turn;

static void *forker(void *arg) {
    (void)arg;
    while (!g_stop) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        if (p > 0) waitpid(p, 0, 0);
    }
    return 0;
}

static void *pinger(void *arg) {
    long id = (long)arg;

    for (int i = 0; i < ROUNDS; i++) {
        pthread_mutex_lock(&g_mu);
        while ((g_turn & 1) != id) pthread_cond_wait(&g_cv, &g_mu);
        g_turn++;
        pthread_cond_signal(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    return 0;
}

int main(void) {
    pthread_t f[2], p[2];

    for (int i = 0; i < 2; i++) CHECK(pthread_create(&f[i], 0, forker, 0) == 0);
    for (long i = 0; i < 2; i++) CHECK(pthread_create(&p[i], 0, pinger, (void *)i) == 0);
    for (int i = 0; i < 2; i++) pthread_join(p[i], 0);
    g_stop = 1;
    for (int i = 0; i < 2; i++) pthread_join(f[i], 0);
    CHECK(g_turn == 2L * ROUNDS);
    REPORT("futex_fork");
}
