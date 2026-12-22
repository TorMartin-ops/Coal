/* Host harness for the crash-consistency suite: runs the seeded workload on an image while logging every write,
 * or mounts an image and checks it against a manifest.
 *   ext2crash run IMG LOG SEED ROUNDS [MIDSYNC]   events on stdout, the write log in blklogwrites format in LOG;
 *                                         MIDSYNC = N: a sync after about one write in N (ext2_crash_workload.h)
 *   ext2crash replace IMG LOG SEED OPS FSYNC EVERY [KIND [NOMEM]]   files or directories replaced by rename (replace_run)
 *   ext2crash waits IMG   how often a few workloads wait for the disk (waits_run)
 *   ext2crash verify IMG MANIFEST ROOT    exit status 0 when the image matches */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int k_mount(const char *img, const char *opts);
void k_sync(void);
void k_shutdown(void);
int k_open(const char *path, int flags, unsigned mode);
int k_close(int h);
long k_pread(int h, void *b, unsigned long n, long off);
long k_pwrite(int h, const void *b, unsigned long n, long off);
int k_ftruncate(int h, long len);
int k_fsync(int h);
int k_mkdir(const char *p, unsigned m);
int k_unlink(const char *p);
int k_rmdir(const char *p);
int k_rename(const char *a, const char *b);
int k_link(const char *a, const char *b);
int k_getdents(int h, void *b, unsigned long n);
struct hstat { unsigned long long ino, nlink, mode, uid, gid, size, blocks, rdev; };
int k_stat(const char *path, int follow, struct hstat *o);
void host_log_open(const char *path);
unsigned long long host_log_count(void);

static int wl_fmt(char *out, unsigned long n, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(out, n, fmt, ap);
    va_end(ap);
    return r;
}
static void wl_emit(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
}
static int wl_open(const char *p, int fl, unsigned mode) { return k_open(p, fl, mode); }
static long wl_pwrite(int fd, const void *b, unsigned long n, long off) { return k_pwrite(fd, b, n, off); }
static int wl_fsync(int fd) { return k_fsync(fd); }
static int wl_close(int fd) { return k_close(fd); }
static int wl_unlink(const char *p) { return k_unlink(p); }
static int wl_rename(const char *a, const char *b) { return k_rename(a, b); }
static int wl_mkdir(const char *p, unsigned m) { return k_mkdir(p, m); }
static int wl_rmdir(const char *p) { return k_rmdir(p); }
static int wl_ftruncate(int fd, long n) { return k_ftruncate(fd, n); }
static int wl_link(const char *a, const char *b) { return k_link(a, b); }
static void wl_sync(void) { k_sync(); }
#include "../../src/CoalOS/userspace/tests/ext2_crash_workload.h"

#define vf_fmt wl_fmt
#define vf_say(...) fprintf(stderr, __VA_ARGS__)
#define vf_strcmp strcmp
#define vf_strlen strlen
#define vf_strncmp strncmp
static int vf_open(const char *p, int fl) { return k_open(p, fl, 0); }
static int vf_close(int fd) { return k_close(fd); }
static long vf_pread(int fd, void *b, unsigned long n, long off) { return k_pread(fd, b, n, off); }
static int vf_getdents(int fd, void *b, unsigned long n) { return k_getdents(fd, b, n); }
#include "../../src/CoalOS/userspace/tests/ext2_verify_core.h"
static int vf_lstat(const char *p, struct vf_stat *o) {
    struct hstat st;

    if (k_stat(p, 0, &st)) return -1;
    o->mode = (unsigned)st.mode;
    o->size = (long)st.size;
    return 0;
}

/* Files that are replaced the way agentd's fs.write does it: a temporary file beside the target, renamed over it. With
 * `fsync` the temporary file is synced before the rename. About one operation in `every` is followed by a sync of the
 * volume, as the flush thread would do. "V path len crc" is printed before a version can reach its name, and
 * "S n" after a sync: the first n entries of the write log were made before it returned. */
static int replace_run(unsigned seed, unsigned ops, int fsync, unsigned every) {
    int bad = 0;

    wl_rng_state = 88172645463325252ull ^ ((unsigned long long)seed * 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < 4; i++) wl_rnd(2);
    for (unsigned n = 0; n < ops + 4; n++) {
        struct wl_file f = { .seed = wl_rnd(1u << 30), .len = wl_len_pick() };
        char to[96];
        unsigned k = n < 4 ? n : wl_rnd(4);
        int fd;

        f.orig = f.len = f.len ? f.len : 1;
        wl_fmt(to, sizeof to, "/crash/r%u", k);
        wl_fmt(f.path, sizeof f.path, "%s.agentd-%08x", to, n);
        wl_emit("V %s %ld %08x\n", to, f.len, wl_crc(&f, f.len));
        fd = wl_open(f.path, WL_O_WRONLY | WL_O_CREAT, 0644);
        if (fd < 0 || wl_write_all(fd, &f)) bad++;
        if (fd >= 0 && fsync) bad += wl_fsync(fd) != 0;
        if (fd >= 0) wl_close(fd);
        if (every && wl_rnd(every) == 0) k_sync();              /* between the file and its rename */
        bad += wl_rename(f.path, to) != 0;
        if (n == 3 || (every && wl_rnd(every) == 0)) { k_sync(); wl_emit("S %llu\n", host_log_count()); }
    }
    return bad;
}

/* The other ways to replace something, by KIND:
 *   cross     the file comes from another directory
 *   link      the target has a second hard link in another directory, and later that name is replaced or removed too
 *   dir       a directory with a file in it over an empty directory
 *   crossdir  the same, from another directory
 * "V path len crc" as above, "A path": path may be absent from here on, "R name [other]": from the next S on one of these names must exist.
 * With `nomem` about one allocation in that many fails during a rename and during a sync that nobody waits for; a rename
 * that says it failed is made again with memory. */
extern unsigned host_fail_every;
extern unsigned long host_failed;

static int new_file(const char *path, const char *shown, int fsync) {
    struct wl_file f = { .seed = wl_rnd(1u << 30), .len = wl_len_pick() };
    int fd, bad = 0;

    f.orig = f.len = f.len ? f.len : 1;
    wl_fmt(f.path, sizeof f.path, "%s", path);
    if (shown) wl_emit("V %s %ld %08x\n", shown, f.len, wl_crc(&f, f.len));
    fd = wl_open(path, WL_O_WRONLY | WL_O_CREAT, 0644);
    if (fd < 0 || wl_write_all(fd, &f)) bad++;
    if (fd >= 0 && fsync) bad += wl_fsync(fd) != 0;
    if (fd >= 0) wl_close(fd);
    return bad;
}

static void sync_maybe(unsigned every, unsigned nomem) {
    if (!every || wl_rnd(every)) return;
    host_fail_every = nomem;
    k_sync();
    host_fail_every = 0;
}

static int rename_nomem(const char *a, const char *b, unsigned nomem) {
    int rc;

    host_fail_every = nomem;
    rc = wl_rename(a, b);
    host_fail_every = 0;
    return rc && nomem ? wl_rename(a, b) : rc;
}

static void sync_told(void) { k_sync(); wl_emit("S %llu\n", host_log_count()); }

static int replace_kinds(const char *kind, unsigned seed, unsigned ops, int fsync, unsigned every, unsigned nomem) {
    int bad = 0, cross = !strncmp(kind, "cross", 5), dir = strstr(kind, "dir") != NULL, link = !strcmp(kind, "link");
    char a[96], b[96], t[96], n1[96];

    wl_rng_state = 88172645463325252ull ^ ((unsigned long long)seed * 0x9e3779b97f4a7c15ull);
    for (int i = 0; i < 4; i++) wl_rnd(2);
    k_mkdir("/crash/a", 0755);
    k_mkdir("/crash/b", 0755);
    k_mkdir("/crash/stage", 0755);
    for (unsigned n = 0; n < ops + 4; n++) {
        unsigned k = n < 4 ? n : wl_rnd(4);

        if (dir) {                                          /* a new target each time: it is empty only once */
            wl_fmt(a, sizeof a, "/crash/a/t%u", n);
            wl_fmt(t, sizeof t, cross ? "/crash/stage/n%u" : "/crash/a/n%u", n);
            wl_emit(cross ? "R %s %s\n" : "R %s\n", a, t);
            bad += k_mkdir(a, 0755) != 0;
            if (wl_rnd(2)) sync_told();
            bad += k_mkdir(t, 0755) != 0;
            wl_fmt(n1, sizeof n1, "%s/f", t);
            wl_fmt(b, sizeof b, "%s/f", a);
            bad += new_file(n1, b, fsync);
            sync_maybe(every, nomem);
            bad += rename_nomem(t, a, nomem) != 0;
        } else {
            wl_fmt(a, sizeof a, "/crash/a/r%u", k);
            wl_fmt(b, sizeof b, "/crash/b/r%u", k);
            wl_fmt(t, sizeof t, cross ? "/crash/stage/n%u" : "/crash/a/n%u", n);
            bad += new_file(t, a, fsync);
            sync_maybe(every, nomem);
            bad += rename_nomem(t, a, nomem) != 0;
            if (link) {
                unsigned what = n < 4 ? 2 : wl_rnd(3);

                sync_maybe(every, nomem);
                if (what == 0) {                            /* the other name of the old file gets a file of its own */
                    wl_fmt(t, sizeof t, "/crash/b/n%u", n);
                    bad += new_file(t, b, fsync);
                    bad += rename_nomem(t, b, nomem) != 0;
                } else if (what == 1) {                     /* ... or goes, and comes back below */
                    wl_emit("A %s\n", b);
                    wl_unlink(b);
                }
                if (what == 2 || (what == 1 && wl_rnd(2))) {        /* both names are one file again */
                    wl_fmt(t, sizeof t, "/crash/b/n%u", n);
                    wl_emit("L %s %s\n", b, a);
                    bad += wl_link(a, t) != 0;
                    bad += rename_nomem(t, b, nomem) != 0;
                    if (wl_rnd(2)) sync_told();             /* a target with two links, on the disk */
                }
            }
        }
        sync_maybe(every, nomem);
        if (n == 3 || (every && wl_rnd(every) == 0)) sync_told();
    }
    if (nomem) fprintf(stderr, "%lu allocations failed\n", host_failed);
    return bad;
}

/* How often a program would have slept for the disk, for the test waits.py: one "name before-the-sync by-the-sync" line each. */
extern unsigned long g_waits;

static void small_file(const char *path) {
    static const unsigned char data[1500] = { 1 };
    int fd = wl_open(path, WL_O_WRONLY | WL_O_CREAT, 0644);

    if (fd < 0 || wl_pwrite(fd, data, sizeof data, 0) != (long)sizeof data) printf("error %s\n", path);
    if (fd >= 0) wl_close(fd);
}

static void waits_tell(const char *name, unsigned long t0) {
    unsigned long t1 = g_waits;

    k_sync();
    printf("%s %lu %lu\n", name, t1 - t0, g_waits - t1);
}

static void waits_run(void) {
    char p[96], q[96];
    unsigned long t;
    int fd;

    k_mkdir("/w", 0755);
    small_file("/w/warm");
    k_sync();
    t = g_waits;                                            /* a tree: 300 directories with a file in each */
    for (int i = 0; i < 300; i++) {
        wl_fmt(p, sizeof p, "/w/d%d", i);
        if (k_mkdir(p, 0755)) printf("error %s\n", p);
        wl_fmt(p, sizeof p, "/w/d%d/f", i);
        small_file(p);
    }
    waits_tell("mkdir", t);
    t = g_waits;                                            /* files with an indirect block */
    for (int i = 0; i < 20; i++) {
        wl_fmt(p, sizeof p, "/w/big%d", i);
        fd = wl_open(p, WL_O_WRONLY | WL_O_CREAT, 0644);
        wl_pwrite(fd, "x", 1, 60000);
        wl_close(fd);
    }
    waits_tell("indirect", t);
    t = g_waits;                                            /* files on the disk, replaced by a rename */
    for (int i = 0; i < 300; i++) {
        wl_fmt(q, sizeof q, "/w/d%d/f", i);
        wl_fmt(p, sizeof p, "/w/d%d/f.new", i);
        small_file(p);
        if (k_rename(p, q)) printf("error %s\n", q);
    }
    waits_tell("replace", t);
    t = g_waits;                                            /* one small new file, synced */
    small_file("/w/one");
    waits_tell("fsync", t);
    t = g_waits;                                            /* 42 MiB of small files: past 1/8 of the harness's 256 MiB */
    for (int i = 0; i < 10800; i++) {
        static const unsigned char data[4096] = { 1 };

        wl_fmt(p, sizeof p, "/w/m%d", i / 100);
        if (i % 100 == 0 && k_mkdir(p, 0755)) printf("error %s\n", p);
        wl_fmt(p, sizeof p, "/w/m%d/%d", i / 100, i);
        fd = wl_open(p, WL_O_WRONLY | WL_O_CREAT, 0644);
        if (fd < 0 || wl_pwrite(fd, data, sizeof data, 0) != (long)sizeof data) printf("error %s\n", p);
        if (fd >= 0) wl_close(fd);
    }
    waits_tell("dirty", t);
}

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "waits")) {
        if (k_mount(argv[2], NULL)) { fprintf(stderr, "mount failed\n"); return 1; }
        waits_run();
        k_shutdown();
        return 0;
    }
    if ((argc == 6 || argc == 7) && !strcmp(argv[1], "run")) {
        if (argc == 7) wl_midsync = (unsigned)atoi(argv[6]);
        host_log_open(argv[3]);
        if (k_mount(argv[2], NULL)) { fprintf(stderr, "mount failed\n"); return 1; }
        k_mkdir("/crash", 0755);
        int bad = wl_run("/crash", (unsigned)atoi(argv[4]), (unsigned)atoi(argv[5]));
        fprintf(stderr, "ext2crash: %d failed calls\n", bad);
        k_sync();
        k_shutdown();
        return bad != 0;
    }
    if (argc >= 8 && argc <= 10 && !strcmp(argv[1], "replace")) {
        host_log_open(argv[3]);
        if (k_mount(argv[2], NULL)) { fprintf(stderr, "mount failed\n"); return 1; }
        k_mkdir("/crash", 0755);
        unsigned seed = (unsigned)atoi(argv[4]), ops = (unsigned)atoi(argv[5]), every = (unsigned)atoi(argv[7]);
        int bad = argc == 8 || !strcmp(argv[8], "plain") ? replace_run(seed, ops, atoi(argv[6]), every)
                  : replace_kinds(argv[8], seed, ops, atoi(argv[6]), every, argc == 10 ? (unsigned)atoi(argv[9]) : 0);
        fprintf(stderr, "ext2crash: %d failed calls\n", bad);
        k_sync();
        k_shutdown();
        return bad != 0;
    }
    if (argc == 5 && !strcmp(argv[1], "verify")) {
        if (k_mount(argv[2], NULL)) { fprintf(stderr, "mount failed\n"); return 1; }
        static char text[1 << 16];
        FILE *f = fopen(argv[3], "r");
        size_t n = f ? fread(text, 1, sizeof text - 1, f) : 0;

        if (f) fclose(f);
        text[n] = 0;
        int bad = vf_check(text, argv[4]);
        k_shutdown();
        return bad != 0;
    }
    fprintf(stderr, "usage: ext2crash run IMG LOG SEED ROUNDS [MIDSYNC] | verify IMG MANIFEST ROOT\n");
    return 2;
}
