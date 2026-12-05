/* Kernel accesses to user memory racing with fork in a sibling thread. fork makes every writable page of the process copy-on-write
 * (and, on SMP, other CPUs are interrupted for the TLB flush), so a system call that writes to a page the thread has just touched must
 * break the copy-on-write itself, whenever it happens: no EFAULT, no short count. Copier threads loop over read/write/pipe, clock_gettime,
 * wait4 status, sigaltstack and getsockopt-like out parameters on their own stack and heap buffers while forker threads fork nonstop. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define ROUNDS 300
#define READ_ROUNDS 20000
#define READ_SECONDS 60

static volatile int g_stop;
static volatile long g_errors;

static void fail(const char *what, long rc) {
    if (__atomic_fetch_add(&g_errors, 1, __ATOMIC_RELAXED) < 8) printf("thr_uaccess: %s failed: rc %ld errno %d\n", what, rc, errno);
}

static void *forker(void *arg) {
    (void)arg;
    while (!g_stop) {
        pid_t p = fork();

        if (p == 0) _exit(0);
        if (p > 0) waitpid(p, 0, 0);
        else { fail("fork", p); sched_yield(); }
    }
    return 0;
}


static void *copier(void *arg) {
    int fds[2];
    char stack_buf[256], back[256];
    char *heap_buf = malloc(4096);
    struct timespec ts;
    stack_t ss;
    int st;

    (void)arg;
    if (pipe(fds)) { fail("pipe", -1); return 0; }
    for (int i = 0; i < ROUNDS; i++) {
        memset(stack_buf, i, sizeof(stack_buf));            /* touch the pages: they are private (writable) again */
        memset(heap_buf, i + 1, 4096);
        if ((i % 100) == 0) { printf("thr_uaccess: copier round %d/%d\n", i, ROUNDS); fflush(stdout); }     /* a stall dump shows where it got to */
        if (write(fds[1], stack_buf, sizeof(stack_buf)) != (ssize_t)sizeof(stack_buf)) fail("write", -1);
        memset(back, 0, sizeof(back));
        if (read(fds[0], back, sizeof(back)) != (ssize_t)sizeof(back)) fail("read", -1);   /* the kernel writes a page that may be COW */
        if (memcmp(back, stack_buf, sizeof(back))) fail("data", 0);
        memset(heap_buf, 7, 4096);
        if (write(fds[1], heap_buf, 4096) != 4096) fail("write 4096", -1);
        if (read(fds[0], heap_buf, 4096) != 4096) fail("read 4096", -1);
        if (clock_gettime(CLOCK_MONOTONIC, &ts)) fail("clock_gettime", -1);
        if (clock_gettime(CLOCK_REALTIME, (struct timespec *)heap_buf)) fail("clock_gettime heap", -1);
        if (sigaltstack(0, &ss)) fail("sigaltstack", -1);
        pid_t p = fork();

        if (p == 0) _exit(i & 0x3f);
        st = -1;
        memset(&st, 0, sizeof(st));
        if (waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st) != (i & 0x3f)) fail("waitpid", -1);
    }
    free(heap_buf);
    return 0;
}

/* One thread reads /dev/zero into a buffer in a tight loop (the kernel writes the page, the thread touches it again so it is private
 * again) while siblings fork without pause: every read must return the full count and leave the buffer zero. */
static void *reader(void *arg) {
    static char buf[4096] __attribute__((aligned(4096)));
    int fd = open("/dev/zero", O_RDONLY);
    struct timespec t0, now;
    int i;

    (void)arg;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (i = 0; i < READ_ROUNDS && fd >= 0; i++) {
        if ((i % 50) == 0) {
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec - t0.tv_sec >= READ_SECONDS) break;      /* a slow kernel (the debug one: a 4 KiB read costs 90 times more CPU) does fewer rounds */
        }
        buf[i & 4095] = 1;                                  /* a write: the page is private to this process again */
        if (read(fd, buf, sizeof(buf)) != (ssize_t)sizeof(buf)) { fail("tight read", -1); break; }
        if (buf[i & 4095] != 0) { fail("tight read data", 0); break; }
    }
    if (i < READ_ROUNDS) printf("thr_uaccess: tight read loop stopped after %d of %d rounds\n", i, READ_ROUNDS);
    if (fd >= 0) close(fd);
    return 0;
}

/* A test that hangs says where: after 200 s of its own time it has the kernel dump every thread (once). */
static void *watchdog(void *arg) {
    (void)arg;
    sleep(200);
    syscall(SYS_reboot, 0xfee1dead, 0, 0x57A11D0Cu);
    return 0;
}

int main(void) {
    cpu_set_t set;
    int n;
    pthread_t f[8], c[8];

    CPU_ZERO(&set);
    n = sched_getaffinity(0, sizeof(set), &set) ? 1 : CPU_COUNT(&set);
    if (n > 4) n = 4;
    pthread_t wd;
    CHECK(pthread_create(&wd, 0, watchdog, 0) == 0);
    pthread_detach(wd);
    printf("thr_uaccess: %d forkers, %d copiers\n", n, n);
    for (int i = 0; i < n; i++) CHECK(pthread_create(&f[i], 0, forker, 0) == 0);
    for (int i = 0; i < n; i++) CHECK(pthread_create(&c[i], 0, copier, 0) == 0);
    for (int i = 0; i < n; i++) pthread_join(c[i], 0);
    g_stop = 1;
    for (int i = 0; i < n; i++) pthread_join(f[i], 0);
    CHECK(g_errors == 0);
    g_stop = 0;                                              /* phase 2: one reader, three forkers */
    pthread_t r, f3[3];

    printf("thr_uaccess: tight read loop against 3 forking siblings\n");
    fflush(stdout);
    for (int i = 0; i < 3; i++) CHECK(pthread_create(&f3[i], 0, forker, 0) == 0);
    CHECK(pthread_create(&r, 0, reader, 0) == 0);
    pthread_join(r, 0);
    g_stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(f3[i], 0);
    CHECK(g_errors == 0);
    REPORT("thr_uaccess");
}
