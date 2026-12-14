/* A stall dump asked for while the system runs (thr_uaccess's watchdog, the stall_demo test) must not crash it: the dump walks the
 * task list, the run queues and the futex table, and a clock event that switched tasks in the middle let the next task exit and
 * be freed under it (KERNEL PANIC in dump_task / rb_node_next / futex_dump at --smp 2). Threads fork, exit and wait on futexes while
 * the main thread asks for a dump again and again. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sys/reboot.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define DUMPS 6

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

static void *pinger(void *arg) {                            /* futex waiters for futex_dump to walk */
    long id = (long)arg;

    while (!g_stop) {
        pthread_mutex_lock(&g_mu);
        while (!g_stop && (g_turn & 1) != id) pthread_cond_wait(&g_cv, &g_mu);
        g_turn++;
        pthread_cond_broadcast(&g_cv);
        pthread_mutex_unlock(&g_mu);
    }
    return 0;
}

int main(void) {
    pthread_t f[3], p[2];
    struct timespec ts = { 0, 30000000 };

    for (int i = 0; i < 3; i++) CHECK(pthread_create(&f[i], 0, forker, 0) == 0);
    for (long i = 0; i < 2; i++) CHECK(pthread_create(&p[i], 0, pinger, (void *)i) == 0);
    for (int i = 0; i < DUMPS; i++) {
        nanosleep(&ts, 0);
        CHECK(syscall(SYS_reboot, 0xfee1dead, 0, 0x57A11D0Cu) == 0);   /* COAL_REBOOT_CMD_STALL_DUMP */
    }
    g_stop = 1;
    pthread_mutex_lock(&g_mu);
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < 3; i++) pthread_join(f[i], 0);
    for (int i = 0; i < 2; i++) pthread_join(p[i], 0);
    REPORT("dump_live");
}
