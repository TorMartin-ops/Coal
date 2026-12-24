/* A thread that has run alone does not pay for it when another one wakes up. Nothing interrupts a CPU with one runnable thread, so its time
 * is charged late; the scheduler placed the newcomer by the sums of before that charge, and the first thread then waited until the
 * newcomer had caught up: 902 ms after 900 ms alone (Linux: 8 ms).
 * One thread spins and notes the longest time it went without the CPU once the other, asleep until then, has started to spin too.
 * With several CPUs both have their own and a pause of the host looks the same, so there the waits are not judged. The argument v
 * prints them. */
#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define MS        1000000L
#define TOGETHER  (1500 * MS)
#define LIMIT     (40 * MS)

static long g_start, g_alone, g_gap[2];
static volatile int g_both;

static long now(void) {
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000L + t.tv_nsec;
}

static void spin(int me) {
    long last = now(), t;

    while ((t = now()) < g_start + g_alone + TOGETHER) {
        if (g_both && t - last > g_gap[me]) g_gap[me] = t - last;
        last = t;
    }
}

static void *first(void *a) { (void)a; spin(0); return 0; }

static void *second(void *a) {
    (void)a;
    usleep((unsigned)(g_alone / 1000));
    g_both = 1;
    spin(1);
    return 0;
}

int main(int argc, char **argv) {
    static const long alone[] = { 100 * MS, 300 * MS, 900 * MS };
    cpu_set_t s;

    CPU_ZERO(&s);
    int one = sched_getaffinity(0, sizeof s, &s) || CPU_COUNT(&s) == 1;
    for (int i = 0; i < 3; i++) {
        pthread_t a, b;

        g_alone = alone[i];
        g_both = 0;
        g_gap[0] = g_gap[1] = 0;
        g_start = now();
        CHECK(!pthread_create(&b, 0, second, 0) && !pthread_create(&a, 0, first, 0));
        pthread_join(a, 0);
        pthread_join(b, 0);
        int ok = !one || (g_gap[0] < LIMIT && g_gap[1] < LIMIT);

        if (!ok || (argc > 1 && argv[1][0] == 'v'))
            printf("sched_alone: after %ld ms alone the first thread waits up to %ld us, the second %ld us\n", g_alone / MS, g_gap[0] / 1000, g_gap[1] / 1000);
        CHECK(ok);
    }
    REPORT("sched_alone");
}
