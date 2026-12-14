/* A sleep ends early only for a signal that is handled. Here every child that exits sends SIGCHLD (ignored) to the process while
 * all threads but the sleeper block it, so the kernel wakes the sleeper for each one: the sleep must go on to its full time.
 * (It used to end at the first such wake-up: thr_uaccess's sleep(200) watchdog returned after milliseconds at --smp 2.) */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define SLEEP_MS 1500

static volatile int g_stop;
static long g_ms[2], g_rc[2];
static struct timespec g_rem;

static long mono_ms(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

static void *forker(void *arg) {
    (void)arg;
    while (!g_stop) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        if (p > 0) waitpid(p, 0, 0);
    }
    return 0;
}

static void *sleeper(void *arg) {
    sigset_t s;
    struct timespec ts = { SLEEP_MS / 1000, (SLEEP_MS % 1000) * 1000000L };

    (void)arg;
    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    pthread_sigmask(SIG_UNBLOCK, &s, 0);                    /* the one thread the kernel can wake for SIGCHLD */
    for (int k = 0; k < 2; k++) {
        long t0 = mono_ms();

        g_rem.tv_sec = g_rem.tv_nsec = 7;
        g_rc[k] = k == 0 ? (nanosleep(&ts, &g_rem) ? -errno : 0)
                         : (clock_nanosleep(CLOCK_MONOTONIC, 0, &ts, 0) ? -1 : 0);
        g_ms[k] = mono_ms() - t0;
    }
    return 0;
}

int main(void) {
    sigset_t s;
    pthread_t f, z;

    sigemptyset(&s);
    sigaddset(&s, SIGCHLD);
    CHECK(pthread_sigmask(SIG_BLOCK, &s, 0) == 0);          /* main and the forker block it; threads inherit the mask */
    CHECK(pthread_create(&f, 0, forker, 0) == 0);
    CHECK(pthread_create(&z, 0, sleeper, 0) == 0);
    pthread_join(z, 0);
    g_stop = 1;
    pthread_join(f, 0);
    for (int k = 0; k < 2; k++) {
        if (g_rc[k] || g_ms[k] < SLEEP_MS) printf("sleep_spurious: sleep %d returned %ld after %ld of %d ms\n", k, g_rc[k], g_ms[k], SLEEP_MS);
        CHECK(g_rc[k] == 0);
        CHECK(g_ms[k] >= SLEEP_MS);
    }
    REPORT("sleep_spurious");
}
