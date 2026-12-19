/* sync() while another thread mounts and unmounts a file system.
 *
 * vfs_sync() walked the mount table with no lock and interrupts on: it tested a mount (in use, not being unmounted) and then
 * used its super block. A clock event after the test let a umount run to its end; the super block was freed, and sync, when it
 * ran again, read the driver and its context through freed memory and could call into it. The flusher thread does the same
 * walk every few seconds.
 *
 * One thread calls sync() in bursts longer than a time slice, with a delay before each burst that grows by one instruction a
 * round, so the slice end falls on every instruction of the walk; a second thread mounts and unmounts a tmpfs all the time.
 * Nothing may crash, every mount and umount must succeed, and sync must not be kept out by the mounts (the test has a budget). The debug kernel poisons freed memory, so there the use of the
 * freed super block is a kernel panic at once; the race checker (docs/testing/racecheck.md) names the two sides. Needs root
 * and a kernel that mounts tmpfs; elsewhere (a Linux host without privileges) the test only reports that. */
#define _GNU_SOURCE
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define SPAN     2048
#define BURST_US 3500
#define DIR      "/tmp/sync_umount_mnt"

static volatile int g_stop;
static volatile long g_mounts, g_errors;

static long mono_us(void) {
    struct timespec ts;

    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000L + ts.tv_nsec / 1000L;
}

static void delay(unsigned long n) {
    unsigned long pairs = n / 2;

    if (n & 1) __asm__ volatile("nop");
    if (pairs) __asm__ volatile("1: dec %0; jnz 1b" : "+r"(pairs) : : "cc");
}

static void *mounter(void *arg) {
    (void)arg;
    while (!g_stop) {
        if (mount("none", DIR, "tmpfs", 0, 0) != 0 || umount(DIR) != 0) g_errors++;
        g_mounts++;
    }
    return 0;
}

int main(int argc, char **argv) {
    long rounds = argc > 1 ? atol(argv[1]) : SPAN, t0;
    unsigned burst;
    pthread_t t;

    mkdir(DIR, 0755);
    if (mount("none", DIR, "tmpfs", 0, 0) != 0) {
        printf("sync_umount: cannot mount a tmpfs here (errno %d): nothing tested\n", errno);
        CHECK(errno == EPERM || errno == ENODEV || errno == EACCES);
        REPORT("sync_umount");
    }
    CHECK(umount(DIR) == 0);
    CHECK(pthread_create(&t, 0, mounter, 0) == 0);
    t0 = mono_us();
    for (int i = 0; i < 64; i++) sync();
    t0 = mono_us() - t0;
    burst = (unsigned)(64L * BURST_US / (t0 > 0 ? t0 : 1)) + 1;
    if (burst > 20000) burst = 20000;
    for (long r = 0; r < rounds; r++) {
        delay((unsigned long)(r % SPAN));
        for (unsigned i = 0; i < burst; i++) sync();
    }
    g_stop = 1;
    pthread_join(t, 0);
    CHECK(g_mounts > 0);
    CHECK(g_errors == 0);
    rmdir(DIR);
    REPORT("sync_umount");
}
