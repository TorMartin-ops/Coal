/* Two tasks that wake each other inside the kernel must not keep every other CPU out of it. The kernel test hook (reboot
 * COAL_REBOOT_CMD_PINGPONG) runs a 2 s wake ping-pong between two threads on one CPU without returning to user mode; one
 * spinner thread per other CPU meanwhile makes system calls. With the big kernel lock held across task switches a spinner on
 * another CPU waited the whole 2 s (S9g: the pipe writers that starved the reader). On a Linux host the hook does not exist
 * (EINVAL/EPERM): the test then only checks that the spinners ran. A user-mode task on the ping-pong's CPU would end the
 * starvation by itself (it returns to user mode), hence no more spinners than other CPUs.
 *
 * What is checked is a count, not a time: the most ping-pong rounds that went by while one CPU waited for the big kernel
 * lock (/proc/bklstat pingpong_wait_rounds). The ticket lock serves a waiter after the CPUs ahead of it, each round the
 * ping-pong makes goes through the lock, so a waiter sees a few rounds; held across the switches it saw all of them. The
 * longest wall-clock gap between two system calls is only printed: with 4 vCPUs on 2 loaded host cores the host leaves a
 * vCPU unrun for a second (1056 ms in a gate run whose waits saw at most a few rounds), which no kernel can prevent. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define MAX_SPINNERS 15
#define PINGPONG_MS  2000
#define MAX_WAIT_ROUNDS 64                                  /* a few per CPU ahead in the queue; the bug: tens of thousands */
#define CMD_PINGPONG 0x57A11D0Fu

static volatile int g_stop, g_started;
static long g_gap_ns[MAX_SPINNERS], g_calls[MAX_SPINNERS];
static int g_spinners = 1;
static long g_rounds[2];

static long now_ns(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

static void *spinner(void *arg) {
    long id = (long)arg, last = now_ns();

    __atomic_add_fetch(&g_started, 1, __ATOMIC_SEQ_CST);
    while (!g_stop) {
        syscall(SYS_getpid);
        long t = now_ns();

        if (t - last > g_gap_ns[id]) g_gap_ns[id] = t - last;
        last = t;
        g_calls[id]++;
    }
    return 0;
}

static void *pinger(void *arg) {
    long id = (long)arg;

    g_rounds[id] = syscall(SYS_reboot, 0xfee1dead, PINGPONG_MS, CMD_PINGPONG, 0);
    return 0;
}

static long bklstat(const char *key, long dflt) {           /* Coal: /proc/bklstat; elsewhere dflt */
    FILE *f = fopen("/proc/bklstat", "r");
    char line[128], fmt[64];
    long v = dflt;

    snprintf(fmt, sizeof fmt, "%s %%ld", key);
    while (f && fgets(line, sizeof line, f)) sscanf(line, fmt, &v);
    if (f) fclose(f);
    return v;
}

static int cpus(void) { return (int)bklstat("cpus", 1); }

int main(int argc, char **argv) {
    (void)argv;
    pthread_t sp[MAX_SPINNERS], pp[2];

    g_spinners = cpus() - 1;
    if (g_spinners < 1) g_spinners = 1;
    if (g_spinners > MAX_SPINNERS) g_spinners = MAX_SPINNERS;

    for (long i = 0; i < g_spinners; i++) pthread_create(&sp[i], 0, spinner, (void *)i);
    while (__atomic_load_n(&g_started, __ATOMIC_SEQ_CST) < g_spinners) sched_yield();
    usleep(50000);
    for (int i = 0; i < g_spinners; i++) g_gap_ns[i] = 0;        /* only the ping-pong counts */
    for (long i = 0; i < 2; i++) pthread_create(&pp[i], 0, pinger, (void *)i);
    for (int i = 0; i < 2; i++) pthread_join(pp[i], 0);
    long waited = bklstat("pingpong_wait_rounds", -1);          /* before the spinners stop: this ping-pong's */
    g_stop = 1;
    for (int i = 0; i < g_spinners; i++) pthread_join(sp[i], 0);

    long worst = 0;

    for (int i = 0; i < g_spinners; i++) {
        CHECK(g_calls[i] > 0);
        if (g_gap_ns[i] > worst) worst = g_gap_ns[i];
    }
    if (argc > 1)                                               /* the counts depend on timing: printed on request only, so that two runs print the same */
        printf("bkl_pingpong: %ld + %ld rounds, longest gap between two system calls %ld ms, most rounds during one wait for the lock %ld\n",
               g_rounds[0], g_rounds[1], worst / 1000000L, waited);
    if (g_rounds[0] >= 0) {                                     /* Coal: both callers did rounds, and no waiter saw many of them */
        CHECK(g_rounds[0] > 0 && g_rounds[1] > 0);
        CHECK(waited >= 0 && waited < MAX_WAIT_ROUNDS);
    }
    REPORT("bkl_pingpong");
}
