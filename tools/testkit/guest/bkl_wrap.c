/* The big kernel lock's ticket counter wraps from 0xFFFFFFFF to 0 while every CPU wants the lock. A waiter that halts on ticket
 * 0xFFFFFFFF must still be woken when its turn comes: the guest finishes instead of hanging. Boot with coal.bkl_wrap=N, so that
 * the counter starts N tickets before the wrap; this program then keeps two threads per CPU in system calls until
 * /proc/bklstat's next_ticket has passed 0, and a while longer. Each call copies 256 KiB of a tmpfs file, so the lock is held
 * long enough for the waiters to halt (bkl_wait halts after 100 spins): the CPU that draws ticket 0xFFFFFFFF is then almost
 * always halted, unless it is CPU 0, which only spins. On a Linux host (no /proc/bklstat) it only checks that the threads ran. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <fcntl.h>
#include <unistd.h>
#include "check.h"

#define MAX_THREADS 32
#define PAST_WRAP   2000u               /* tickets taken after the wrap before the threads stop */
#define CHUNK       (256 * 1024)

static int g_fd;

static volatile int g_stop;
static long g_calls[MAX_THREADS];

static void *spinner(void *arg) {
    long id = (long)arg;
    char *buf = malloc(CHUNK);

    while (!g_stop && buf) {
        if (pread(g_fd, buf, CHUNK, 0) != CHUNK) break;
        g_calls[id]++;
    }
    free(buf);
    return 0;
}

/* -1: no /proc/bklstat (not Coal). */
static long stat_of(const char *key) {
    FILE *f = fopen("/proc/bklstat", "r");
    char line[128];
    size_t kl = strlen(key);
    long v = -1;

    while (f && fgets(line, sizeof line, f))
        if (!strncmp(line, key, kl) && line[kl] == ' ') v = strtol(line + kl + 1, NULL, 10);
    if (f) fclose(f);
    return v;
}

int main(void) {
    pthread_t th[MAX_THREADS];
    long cpus = stat_of("cpus"), first = stat_of("next_ticket"), halts0 = stat_of("halts");
    int n = (int)(cpus > 0 ? 2 * cpus : 2);

    if (n > MAX_THREADS) n = MAX_THREADS;
    char *block = calloc(1, CHUNK);
    g_fd = open("/tmp/bkl_wrap.dat", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(g_fd >= 0 && block && write(g_fd, block, CHUNK) == CHUNK);
    free(block);
    unlink("/tmp/bkl_wrap.dat");
    printf("bkl_wrap: %ld cpus, next ticket %ld, %d threads\n", cpus, first, n);
    for (long i = 0; i < n; i++) pthread_create(&th[i], 0, spinner, (void *)i);

    if (cpus > 1) {
        CHECK(first >= 0x80000000L);                /* still before the wrap: otherwise raise coal.bkl_wrap */
        unsigned long prev = (unsigned long)first, now;
        int wrapped = 0;

        for (;;) {
            usleep(10000);
            now = (unsigned long)stat_of("next_ticket");
            if (!wrapped && now < prev) { wrapped = 1; printf("bkl_wrap: the ticket counter wrapped\n"); }
            if (wrapped && now >= PAST_WRAP) break;
            prev = now;
        }
        CHECK(wrapped);
        printf("bkl_wrap: %ld halted waits during the run\n", stat_of("halts") - halts0);
    } else {
        usleep(200000);
    }
    g_stop = 1;
    long total = 0;

    for (int i = 0; i < n; i++) { pthread_join(th[i], 0); total += g_calls[i]; }
    CHECK(total > 0);
    REPORT("bkl_wrap");
}
