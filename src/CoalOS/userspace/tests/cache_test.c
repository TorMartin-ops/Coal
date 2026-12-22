/* The file system caches in a guest of 128 MiB: data that fits in memory is read from the disk once. Every check counts the
 * disk commands in /proc/cachestat, not time. Run without the flush thread (coal.flush=0), so that dirty metadata becomes
 * clean at the sync here and at no other moment. */

#include <libc/dirent.h>
#include <libc/errno.h>
#include <libc/fcntl.h>
#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/sys/wait.h>
#include <libc/syscall.h>
#include <libc/unistd.h>
#include "check.h"

#define ROOT  "/var/cache_test"
#define DIRS  2600                      /* a block each: more than 1/16 of 128 MiB (2048 blocks) */
#define BIG   (76L << 20)               /* more than half of the memory, less than what is free */

static char g_buf[65536];

/* The number after `word` in the line of /proc/cachestat that starts with `line`, or the n-th number of the line. */
static long stat_of(const char *line, int n) {
    char buf[1024];
    int fd = open("/proc/cachestat", O_RDONLY);
    long len = fd < 0 ? 0 : read(fd, buf, sizeof buf - 1);
    const char *p;

    if (fd >= 0) close(fd);
    buf[len > 0 ? len : 0] = 0;
    p = strstr(buf, line);
    if (!p) return -1;
    for (;; p++) {
        if (*p < '0' || *p > '9') { if (!*p || *p == '\n') return -1; continue; }
        if (!n--) return strtol(p, NULL, 10);
        while (*p >= '0' && *p <= '9') p++;
        p--;
    }
}

static long disk_reads(void) { return stat_of("disk reads", 0); }

static void name_of(char *out, int d, const char *leaf) { snprintf(out, 96, ROOT "/%d/%d%s", d % 50, d, leaf); }

/* Lists every directory and looks at every file, like find or git status. Returns the number of files with the right size. */
static int walk(void) {
    int good = 0;

    for (int d = 0; d < DIRS; d++) {
        struct stat st;
        struct dirent *e;
        char p[96];
        DIR *dir;

        name_of(p, d, "");
        dir = opendir(p);
        if (!dir) continue;
        while ((e = readdir(dir))) {
            if (e->d_name[0] == '.') continue;
            name_of(p, d, "/f");
            good += stat(p, &st) == 0 && st.st_size == 1 + d % 100;
        }
        closedir(dir);
    }
    return good;
}

/* Disk commands of one more walk. */
static long walk_reads(void) {
    long before = disk_reads();

    CHECK(walk() == DIRS);
    return disk_reads() - before;
}

static void make_tree(void) {
    char p[96];

    mkdir(ROOT, 0755);
    for (int i = 0; i < 50; i++) { snprintf(p, sizeof p, ROOT "/%d", i); mkdir(p, 0755); }
    for (int d = 0; d < DIRS; d++) {
        int fd;

        if (d == DIRS * 3 / 4) sync();          /* what the flush thread does at a moment nobody chose */
        name_of(p, d, "");
        mkdir(p, 0755);
        name_of(p, d, "/f");
        fd = open(p, O_WRONLY | O_CREAT, 0644);
        if (fd >= 0) { write(fd, g_buf, (size_t)(1 + d % 100)); close(fd); }
    }
}

static long read_big(void) {
    int fd = open(ROOT "/big", O_RDONLY);
    long n, sum = 0;

    while (fd >= 0 && (n = read(fd, g_buf, sizeof g_buf)) > 0) sum += n;
    if (fd >= 0) close(fd);
    return sum;
}

/* A child that needs mb MiB of memory gets it (exit status 0) or is killed. */
static int hog(long mb) {
    int st = -1;
    pid_t kid = fork();

    if (kid == 0) {
        char *m = malloc((size_t)mb << 20);

        if (!m) _exit(2);
        for (long i = 0; i < mb << 20; i += 4096) m[i] = (char)(i >> 12);
        for (long i = 0; i < mb << 20; i += 4096) if (m[i] != (char)(i >> 12)) _exit(3);
        _exit(0);
    }
    waitpid(kid, &st, 0);
    return st;
}

/* Pressure from several processes at once (made for coaltest --smp 4): each round four of them touch memory that is only
 * there if the caches give it back, while two others read a file that is cached and put it back into the cache. Nobody may
 * be killed, no read may fail. */
#define HOGS    4
#define HOG_MB  21L
#define READERS 2
#define ROUNDS  6

static int pressure(void) {
    long before;
    int fd = open(ROOT "/big", O_WRONLY | O_CREAT, 0644);

    for (long n = 0; n < BIG; n += (long)sizeof g_buf) if (write(fd, g_buf, sizeof g_buf) != (long)sizeof g_buf) break;
    close(fd);
    sync();
    CHECK(read_big() == BIG);
    before = stat_of("page", 2);
    for (int round = 0; round < ROUNDS; round++) {
        pid_t kid[HOGS + READERS];

        for (int k = 0; k < HOGS + READERS; k++) {
            kid[k] = fork();
            if (kid[k]) continue;
            if (k >= HOGS) _exit(read_big() == BIG && walk() == DIRS ? 0 : 4);
            char *m = malloc((size_t)HOG_MB << 20);

            if (!m) _exit(2);
            for (int pass = 0; pass < 3; pass++)
                for (long i = 0; i < HOG_MB << 20; i += 4096) {
                    if (pass && m[i] != (char)(i >> 12 ^ k)) _exit(3);
                    m[i] = (char)(i >> 12 ^ k);
                }
            _exit(0);
        }
        for (int k = 0; k < HOGS + READERS; k++) {
            int st = -1;

            CHECK(kid[k] > 0 && waitpid(kid[k], &st, 0) == kid[k] && st == 0);
            if (st) printf("round %d: %s %d ended with status %#x\n", round, k < HOGS ? "hog" : "reader", k, (unsigned)st);
        }
    }
    CHECK(stat_of("page", 2) > before + (BIG >> 12) / 2);       /* the memory did come from the cache */
    CHECK(walk() == DIRS && read_big() == BIG);
    return check_report("cache_test pressure");
}

int main(int argc, char **argv) {
    long r, held;
    int fd;

    memset(g_buf, 'x', sizeof g_buf);
    if (argc > 1 && !strcmp(argv[1], "pressure")) { make_tree(); return pressure(); }
    CHECK(disk_reads() >= 0);
    make_tree();
    walk();
    CHECK(walk_reads() == 0);          /* part clean, part dirty, and memory is free: there is no reason to drop any */
    sync();
    walk();
    CHECK(walk_reads() == 0);          /* all clean */
    CHECK(walk_reads() == 0);
    CHECK(stat_of("buffer", 2) == 0);       /* nothing was dropped to make room */

    /* a file larger than half of the memory, which fits in what is free */
    fd = open(ROOT "/big", O_WRONLY | O_CREAT, 0644);
    for (long n = 0; n < BIG; n += (long)sizeof g_buf) if (write(fd, g_buf, sizeof g_buf) != (long)sizeof g_buf) break;
    close(fd);
    sync();
    CHECK(read_big() == BIG);
    r = disk_reads();
    CHECK(read_big() == BIG);
    CHECK(disk_reads() - r == 0);
    CHECK(walk_reads() == 0);

    /* a process that needs the memory gets it from the caches, and what was cached is still right afterwards */
    held = stat_of("page", 3);
    CHECK(hog(104) == 0);
    CHECK(stat_of("page", 3) < held / 2);   /* file pages first; the metadata of a modest tree goes last */
    CHECK(walk() == DIRS);
    CHECK(walk_reads() == 0);
    CHECK(read_big() == BIG);
    return check_report("cache_test");
}
