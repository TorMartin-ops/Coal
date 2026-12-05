/* Copy-on-write across CPUs. A writer thread stores an increasing counter into a page without pause (and publishes the last value it has
 * stored); the main thread forks. The child must see a snapshot: the value it reads is at least the one published before the fork and does not
 * change while the writer goes on writing (a CPU that kept a writable TLB entry after fork() would write into the frame the child shares). The
 * parent's own writes after the fork must be copy-on-write too: its first write to the page faults and the child never sees it. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define ROUNDS    3000
#define MAX_SECS  40

static volatile long g_page[512] __attribute__((aligned(4096)));
static volatile long g_published;
static volatile int g_stop;

static void *writer(void *arg) {
    long v = 0;

    (void)arg;
    while (!g_stop) {
        v++;
        g_page[0] = v;
        __atomic_store_n(&g_published, v, __ATOMIC_RELEASE);
    }
    return 0;
}

int main(void) {
    pthread_t w;
    struct timespec t0, now;
    int bad = 0, round;

    CHECK(pthread_create(&w, 0, writer, 0) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (round = 0; round < ROUNDS; round++) {
        long before = __atomic_load_n(&g_published, __ATOMIC_ACQUIRE);
        pid_t p = fork();

        if (p == 0) {
            long a = g_page[0], b;

            struct timespec c0, c1;                             /* the writer keeps going meanwhile: watch the page for 0.3 ms of guest time */

            b = a;
            clock_gettime(CLOCK_MONOTONIC, &c0);
            do {
                if (g_page[0] != a) b = g_page[0];
                clock_gettime(CLOCK_MONOTONIC, &c1);
            } while ((c1.tv_sec - c0.tv_sec) * 1000000000L + (c1.tv_nsec - c0.tv_nsec) < 300000L);
            _exit(a >= before && a == b ? 0 : 1);
        }
        if (p < 0) { bad++; break; }
        g_page[1] = round;                                      /* the parent's write after the fork: copy on write */
        int st = 0;

        if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != 0) { bad++; if (bad < 5) printf("tlb_cow: round %d: the child saw a page that changed or predates the fork\n", round); }
        if (g_page[1] != round) { bad++; if (bad < 5) printf("tlb_cow: round %d: the parent's write was lost\n", round); }
        if ((round % 64) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - t0.tv_sec >= MAX_SECS) { round++; break; }
        }
    }
    g_stop = 1;
    pthread_join(w, 0);
    CHECK(bad == 0);
    CHECK(round >= 100);                                        /* enough forks to mean something, even on the debug kernel (about 190 in 40 s there) */
    if (round < ROUNDS) printf("tlb_cow: stopped after %d of %d rounds\n", round, ROUNDS);
    REPORT("tlb_cow");
}
