/* read(2) of cached files, which runs without the big kernel lock when the guest has several CPUs (kernel/fs/vfs/read_fast.c). Each group
 * lets that read meet one thing that the lock used to keep away from it:
 *  - results: sizes, ends of files and errors are those of the ordinary read, also where the fast one has to give up part of the way;
 *  - offsets: threads that share a descriptor get every record once;
 *  - rewrite: a reader sees a write whole or not at all (Coal's rule, not Linux's: both hold the inode's mutex);
 *  - truncate: a reader never sees bytes that were not in the file (the same);
 *  - reopen: the descriptor is closed and given to another file under the reader: the reader may hold the last reference;
 *  - buffer: the reader's buffer is unmapped, forked and write-protected under it: a frame that has gone to somebody else stays clean;
 *  - signals: a signal for a thread that does nothing but read arrives.
 * On Coal with several CPUs the test also checks that the fast read was used at all (/proc/bklstat). */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define READERS 3
#define DIR     "/fast_read.d"

static volatile int g_stop;
static volatile long g_bad, g_reads;
static int g_coal, g_cpus;

static long bklstat(const char *key) {
    char buf[2048], *p;
    int fd = open("/proc/bklstat", O_RDONLY);
    ssize_t n = fd < 0 ? -1 : read(fd, buf, sizeof buf - 1);

    if (fd >= 0) close(fd);
    if (n <= 0) return -1;
    buf[n] = 0;
    p = strstr(buf, key);
    return p ? atol(p + strlen(key)) : -1;
}

/* A file of n bytes, byte i = v + i / 4096 * step, read once so that it is cached and its access time is set. */
static void make_file(const char *path, size_t n, uint8_t v, int step) {
    uint8_t *b = malloc(n);
    int fd = open(path, O_CREAT | O_TRUNC | O_RDWR, 0644);

    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)(v + (i / 4096) * (size_t)step);
    CHECK(fd >= 0 && write(fd, b, n) == (ssize_t)n);
    lseek(fd, 0, SEEK_SET);
    CHECK(read(fd, b, n) == (ssize_t)n);
    close(fd);
    free(b);
}

static void with_threads(void *(*fn)(void *), int n, void (*body)(void)) {
    pthread_t t[READERS];

    g_stop = 0;
    g_bad = g_reads = 0;
    for (long i = 0; i < n; i++) CHECK(!pthread_create(&t[i], 0, fn, (void *)i));
    if (body) { while (g_reads < n * 4) sched_yield(); body(); }
    g_stop = 1;
    for (int i = 0; i < n; i++) pthread_join(t[i], 0);
    CHECK(g_bad == 0);
    CHECK(g_reads > 0);
}

/* ---- results ------------------------------------------------------------------------ */

static void results(void) {
    const char *f = DIR "/a";
    size_t size = 5 * 4096 + 100;
    uint8_t *b = mmap(0, 16 * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int fd, st, ok = 1;

    make_file(f, size, 1, 1);
    fd = open(f, O_RDONLY);
    for (size_t at = 0; at < size + 5000; at += 777)            /* every place against every kind of length */
        for (size_t len = 1; len < 9000; len = len * 3 + 1) {
            size_t want = at >= size ? 0 : size - at < len ? size - at : len;

            memset(b, 0xee, 9001);
            lseek(fd, (off_t)at, SEEK_SET);
            ok &= read(fd, b, len) == (ssize_t)want && lseek(fd, 0, SEEK_CUR) == (off_t)(at + want) && b[want] == 0xee;
            for (size_t i = 0; i < want; i++) ok &= b[i] == (uint8_t)(1 + (at + i) / 4096);
        }
    CHECK(ok);
    madvise(b, 16 * 4096, MADV_DONTNEED);                       /* a buffer whose pages do not exist yet */
    lseek(fd, 0, SEEK_SET);
    CHECK(read(fd, b, 1 << 20) == (ssize_t)size && b[0] == 1 && b[size - 1] == 6 && b[size] == 0);
    CHECK(read(fd, b, 10) == 0);
    pid_t p = fork();                                           /* a buffer shared copy-on-write: the parent's stays as it is */
    if (!p) { lseek(fd, 4096, SEEK_SET); _exit(read(fd, b, 4096) == 4096 && b[0] == 2 ? 0 : 1); }
    CHECK(waitpid(p, &st, 0) == p && st == 0 && b[0] == 1);
    lseek(fd, 0, SEEK_SET);
    mprotect(b + 4096, 4096, PROT_READ);                        /* the second page of the buffer: read-only, then nothing at all */
    ssize_t n = read(fd, b, 8192);
    CHECK((n == 4096 || (n == -1 && errno == EFAULT)) && b[4096] == 2);
    mprotect(b + 4096, 4096, PROT_NONE);
    CHECK(read(fd, b + 4096, 100) == -1 && errno == EFAULT);
    mprotect(b + 4096, 4096, PROT_READ | PROT_WRITE);
    CHECK(b[4096] == 2);
    static volatile uintptr_t bad[] = { 8, 0xffff800000100000ul, 0xffffffff80100000ul, 0x00007ffffffff000ul - 50, ~0ul - 50 };
    for (int i = 0; i < 5; i++) CHECK(syscall(SYS_read, fd, bad[i], 100) == -1 && errno == EFAULT);
    close(fd);
    CHECK(read(fd, b, 1) == -1 && errno == EBADF);
    CHECK(read(-1, b, 1) == -1 && errno == EBADF);
    CHECK(read(1 << 25, b, 1) == -1 && errno == EBADF);
    fd = open(f, O_WRONLY);
    CHECK(read(fd, b, 1) == -1 && errno == EBADF);
    close(fd);
    fd = open(f, O_PATH);
    CHECK(read(fd, b, 1) == -1 && errno == EBADF);
    close(fd);
    fd = open(DIR, O_RDONLY);
    CHECK(read(fd, b, 1) == -1 && errno == EISDIR);
    close(fd);
    fd = open(f, O_RDWR);                                       /* bytes stored through a mapping are what a read returns */
    uint8_t *m = mmap(0, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ok = 1;
    for (int i = 0; i < 50; i++) { m[i] = (uint8_t)(100 + i); lseek(fd, i, SEEK_SET); ok &= read(fd, b, 1) == 1 && b[0] == 100 + i; }
    CHECK(ok);
    munmap(m, 4096);
    close(fd);
    munmap(b, 16 * 4096);
}

/* ---- offsets ------------------------------------------------------------------------- */

#define RECORDS 12000
static int g_fd;
static uint8_t g_got[RECORDS];

static void *offsets_reader(void *a) {
    uint32_t r[4];
    ssize_t n;

    (void)a;
    while ((n = read(g_fd, r, sizeof r)) == sizeof r) {
        if (r[0] >= RECORDS || r[1] != r[0] || r[2] != r[0] || r[3] != r[0]) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
        else __atomic_add_fetch(&g_got[r[0]], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    }
    if (n) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
    return 0;
}

static void offsets(void) {
    static uint32_t r[RECORDS][4];
    int once = 1;

    for (uint32_t i = 0; i < RECORDS; i++) r[i][0] = r[i][1] = r[i][2] = r[i][3] = i;
    g_fd = open(DIR "/o", O_CREAT | O_TRUNC | O_RDWR, 0644);
    CHECK(write(g_fd, r, sizeof r) == sizeof r);
    for (int round = 0; round < 4; round++) {
        memset(g_got, 0, sizeof g_got);
        lseek(g_fd, 0, SEEK_SET);
        with_threads(offsets_reader, READERS, 0);
        for (int i = 0; i < RECORDS; i++) once &= g_got[i] == 1;
    }
    CHECK(once);
    close(g_fd);
}

/* ---- rewrite, truncate --------------------------------------------------------------- */

#define SPAN (4 * 4096)

static void *span_reader(void *a) {
    static __thread uint8_t b[SPAN];
    int fd = open(DIR "/w", O_RDONLY);

    while (!g_stop) {
        lseek(fd, 0, SEEK_SET);
        ssize_t n = read(fd, b, SPAN);

        if (n < 0 || (a && n != SPAN)) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
        for (ssize_t i = 1; i < n; i++)
            if (b[i] != b[0]) { __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED); break; }
        __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    }
    close(fd);
    return 0;
}

static void *rewrite_reader(void *a) { (void)a; return span_reader((void *)1); }
static void *truncate_reader(void *a) { (void)a; return span_reader(0); }

static void rewrite_body(void) {
    static uint8_t b[SPAN];
    int fd = open(DIR "/w", O_WRONLY), ok = 1;

    for (int i = 0; i < 1500; i++) { memset(b, i, SPAN); ok &= pwrite(fd, b, SPAN, 0) == SPAN; }
    CHECK(ok);
    close(fd);
}

static void truncate_body(void) {
    static uint8_t b[SPAN];
    int fd = open(DIR "/w", O_WRONLY), ok = 1;

    memset(b, 0x55, SPAN);
    for (int i = 0; i < 800; i++) ok &= ftruncate(fd, (i * 1237) % SPAN) == 0 && ftruncate(fd, 0) == 0 && pwrite(fd, b, SPAN, 0) == SPAN;
    CHECK(ok);
    close(fd);
}

static void rewrite(void) {
    make_file(DIR "/w", SPAN, 0, 0);
    if (g_coal) with_threads(rewrite_reader, READERS, rewrite_body);        /* Linux does not promise this one */
}

static void truncate_(void) {
    make_file(DIR "/w", SPAN, 0x55, 0);
    if (g_coal) with_threads(truncate_reader, READERS, truncate_body);      /* nor this: a page cut short under a reader shows zeros */
}

/* ---- reopen --------------------------------------------------------------------------- */

static void *reopen_reader(void *a) {
    uint8_t b[600];

    (void)a;
    while (!g_stop) {
        ssize_t n = read(g_fd, b, sizeof b);

        if (n < 0 && errno != EBADF) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
        for (ssize_t i = 0; i < n; i++)
            if (b[i] != b[0] || (b[0] != 0x11 && b[0] != 0x22)) { __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED); break; }
        __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    }
    return 0;
}

static void reopen_body(void) {
    int ok = 1;

    for (int i = 0; i < 6000; i++) {
        close(g_fd);
        ok &= open(i & 1 ? DIR "/r1" : DIR "/r2", O_RDONLY) == g_fd;
        if (i % 16 == 0) { unlink(DIR "/r2"); int fd = open(DIR "/r2", O_CREAT | O_WRONLY, 0644); ok &= write(fd, "\"\"\"\"", 4) == 4; close(fd); }
    }
    CHECK(ok);
}

static void reopen(void) {
    make_file(DIR "/r1", 9000, 0x11, 0);
    make_file(DIR "/r2", 500, 0x22, 0);
    g_fd = open(DIR "/r1", O_RDONLY);
    with_threads(reopen_reader, READERS, reopen_body);
    close(g_fd);
}

/* ---- buffer --------------------------------------------------------------------------- */

#define AREA (4 * 4096)
static uint8_t *g_area;

static void *buffer_reader(void *a) {
    int fd = open(DIR "/b", O_RDONLY);

    (void)a;
    while (!g_stop) {
        lseek(fd, 0, SEEK_SET);
        ssize_t n = read(fd, g_area, AREA);

        if (n < 0 && errno != EFAULT) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    }
    close(fd);
    return 0;
}

static void buffer_body(void) {
    int clean = 1, st, forks = 1;

    for (int i = 0; i < 1200; i++) {
        munmap(g_area, AREA);
        uint8_t *p = mmap(0, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);   /* perhaps the frames of the area */
        if (p == g_area) { mmap(g_area, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0); continue; }
        for (int k = 0; k < 3; k++) for (int j = 0; j < AREA; j += 64) clean &= ((volatile uint8_t *)p)[j] == 0;
        munmap(p, AREA);
        mmap(g_area, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
        if (i % 40 == 0) {                                     /* the child's copy must not change under it */
            pid_t c = fork();

            if (!c) {
                uint8_t was[AREA / 64];

                for (int j = 0; j < AREA / 64; j++) was[j] = g_area[j * 64];
                for (int k = 0; k < 20; k++) for (int j = 0; j < AREA / 64; j++) if (((volatile uint8_t *)g_area)[j * 64] != was[j]) _exit(1);
                _exit(0);
            }
            forks &= waitpid(c, &st, 0) == c && st == 0;
        }
        if (i % 8 == 0) {                                      /* read-only: what is there stays */
            mprotect(g_area, AREA, PROT_READ);
            uint8_t was = *(volatile uint8_t *)g_area;
            for (int k = 0; k < 200; k++) clean &= *(volatile uint8_t *)g_area == was;
            mprotect(g_area, AREA, PROT_READ | PROT_WRITE);
        }
    }
    CHECK(clean);
    CHECK(forks);
}

static void buffer(void) {
    make_file(DIR "/b", AREA, 0xa5, 0);
    g_area = mmap(0, AREA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    with_threads(buffer_reader, READERS, buffer_body);
    munmap(g_area, AREA);
}

/* ---- signals ------------------------------------------------------------------------- */

static volatile int g_sigs, g_tid;

static void on_usr1(int s) { (void)s; g_sigs++; }

static void *signal_reader(void *a) {
    uint8_t b[100];
    int fd = open(DIR "/b", O_RDONLY);

    (void)a;
    lseek(fd, 0, SEEK_END);
    g_tid = (int)syscall(SYS_gettid);
    while (!g_stop) {                                           /* at the end of the file: no other system call in the loop */
        if (read(fd, b, sizeof b) != 0) __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_reads, 1, __ATOMIC_RELAXED);
    }
    close(fd);
    return 0;
}

static void signals_body(void) {
    for (int i = 0; i < 1000; i++) {
        int was = g_sigs;

        syscall(SYS_tgkill, getpid(), g_tid, SIGUSR1);
        while (g_sigs == was) sched_yield();                    /* lost: the test hangs here and is reported */
    }
    CHECK(g_sigs == 1000);
}

static void signals(void) {
    signal(SIGUSR1, on_usr1);
    with_threads(signal_reader, 1, signals_body);
}

int main(void) {
    char line[512] = "";
    int fd = open("/proc/cmdline", O_RDONLY);

    if (fd >= 0) { ssize_t n = read(fd, line, sizeof line - 1); line[n > 0 ? n : 0] = 0; close(fd); }
    g_cpus = (int)bklstat("cpus ");
    g_coal = g_cpus > 0;
    mkdir(DIR, 0755);
    long before = bklstat("fast_done ");
    RUN(results);
    RUN(offsets);
    RUN(rewrite);
    RUN(truncate_);
    RUN(reopen);
    RUN(buffer);
    RUN(signals);
    if (g_coal && (g_cpus > 1 || strstr(line, "coal.fast1=1")) && !strstr(line, "coal.bkl=")) CHECK(bklstat("fast_done ") - before > 10000);
    if (g_coal && strstr(line, "coal.bkl=")) CHECK(bklstat("fast_done ") == 0);
    const char *names[] = { "a", "o", "w", "r1", "r2", "b" };
    for (int i = 0; i < 6; i++) { char p[64]; snprintf(p, sizeof p, DIR "/%s", names[i]); unlink(p); }
    CHECK(rmdir(DIR) == 0);
    REPORT("fast_read");
}
