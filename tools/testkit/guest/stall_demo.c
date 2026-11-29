/* Deadlocks two threads on two kernel mutexes (debug kernel only), asks for a stall dump and checks that the kernel log
 * names the mutex each thread waits for and its owner: thread A's tid as the owner of what B waits for, and the reverse. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <unistd.h>
#include "check.h"

#define MAGIC1 0xfee1dead
#define CMD_STALL_DUMP 0x57A11D0Cu
#define CMD_DEADLOCK   0x57A11D0Du
#define CMD_UNLOCK     0x57A11D0Eu

static volatile long tid_of[2];

static void *worker(void *arg) {
    long which = (long)arg;

    tid_of[which] = syscall(SYS_gettid);
    syscall(SYS_reboot, MAGIC1, which, CMD_DEADLOCK);
    return NULL;
}

/* "waits for mutex M owned by tid N": true if a line of `log` has `waiter` as its thread and `owner` in it. */
static int names_owner(const char *log, long waiter, long owner) {
    char head[64], tail[64];

    snprintf(head, sizeof head, "tid %ld ", waiter);
    snprintf(tail, sizeof tail, "owned by tid %ld", owner);
    for (const char *p = log; (p = strstr(p, head)); p++) {      /* the next thread's header ends this thread's lines */
        const char *end = strstr(p + 1, "\n  tid ");
        const char *w = strstr(p, "waits for mutex");
        const char *o = strstr(p, tail);
        if (w && o && (!end || (w < end && o < end))) return 1;
    }
    return 0;
}

static void deadlock_dump(void) {
    pthread_t t[2];
    static char log[256 * 1024];

    for (long i = 0; i < 2; i++) pthread_create(&t[i], NULL, worker, (void *)i);
    sleep(1);                                                    /* both are asleep on each other's mutex now */
    CHECK(syscall(SYS_reboot, MAGIC1, 0, CMD_STALL_DUMP) == 0);
    long n = syscall(SYS_syslog, 3, log, sizeof log - 1);        /* the kernel log, most recent part */
    CHECK(n > 0);
    log[n > 0 ? n : 0] = 0;
    CHECK(strstr(log, "STALL DUMP (requested)") != NULL);
    CHECK(tid_of[0] > 0 && tid_of[1] > 0);
    CHECK(names_owner(log, tid_of[1], tid_of[0]));               /* B waits for the mutex A owns */
    CHECK(names_owner(log, tid_of[0], tid_of[1]));               /* and A for the one B owns */
    syscall(SYS_reboot, MAGIC1, 0, CMD_UNLOCK);                  /* unwinds the deadlock so the process can exit */
    for (int i = 0; i < 2; i++) pthread_join(t[i], NULL);
}

int main(void) {
    RUN(deadlock_dump);
    REPORT("stall_demo");
}
