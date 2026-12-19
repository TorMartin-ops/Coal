/* Host harness for the crash-consistency suite: runs the seeded workload on an image while logging every write,
 * or mounts an image and checks it against a manifest.
 *   ext2crash run IMG LOG SEED ROUNDS [MIDSYNC]   events on stdout, the write log in blklogwrites format in LOG;
 *                                         MIDSYNC = N: a sync after about one write in N (ext2_crash_workload.h)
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

int main(int argc, char **argv) {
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
