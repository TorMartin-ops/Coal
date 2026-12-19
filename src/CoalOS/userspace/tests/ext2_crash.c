/* Guest side of the ext2 crash-consistency suite: runs the seeded workload of ext2_crash_workload.h.
 * usage: ext2_crash SEED ROUNDS [ROOT [MIDSYNC]]   (ROOT default /var/crash, created here; MIDSYNC: see the workload) */

#include <libc/fcntl.h>
#include <libc/stdarg.h>
#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/syscall.h>
#include <libc/unistd.h>

#define wl_fmt snprintf
#define wl_emit printf
static int wl_open(const char *p, int fl, unsigned mode) { return (int)__sc(SYS_OPEN, (long)p, fl, mode, 0, 0); }
static long wl_pwrite(int fd, const void *b, unsigned long n, long off) { return __sc(SYS_PWRITE64, fd, (long)b, (long)n, off, 0); }
static int wl_fsync(int fd) { return fsync(fd); }
static int wl_close(int fd) { return close(fd); }
static int wl_unlink(const char *p) { return unlink(p); }
static int wl_rename(const char *a, const char *b) { return rename(a, b); }
static int wl_mkdir(const char *p, unsigned m) { return mkdir(p, m); }
static int wl_rmdir(const char *p) { return rmdir(p); }
static int wl_ftruncate(int fd, long n) { return (int)__sc(SYS_FTRUNCATE, fd, n, 0, 0, 0); }
static int wl_link(const char *a, const char *b) { return link(a, b); }
static void wl_sync(void) { sync(); }

#include "ext2_crash_workload.h"

int main(int argc, char **argv) {
    const char *root = argc > 3 ? argv[3] : "/var/crash";
    int bad;

    if (argc < 3) { printf("usage: ext2_crash SEED ROUNDS [ROOT [MIDSYNC]]\n"); return 2; }
    if (argc > 4) wl_midsync = (unsigned)atoi(argv[4]);
    mkdir(root, 0755);
    bad = wl_run(root, (unsigned)atoi(argv[1]), (unsigned)atoi(argv[2]));
    printf("ext2_crash: %d failed calls\n", bad);
    return bad != 0;
}
