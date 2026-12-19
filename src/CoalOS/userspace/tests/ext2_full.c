/* ext2 on a nearly empty small volume: running out of blocks and of inodes. Everything happens below DIR (default
 * /var/ext2_full). The volume must be small (the test image is a few MiB) so that it fills in reasonable time. */

#include <libc/errno.h>
#include <libc/fcntl.h>
#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/sys/statfs.h>
#include <libc/syscall.h>
#include <libc/unistd.h>
#include "check.h"

static char g_dir[96] = "/var/ext2_full";

static const char *P(const char *name) {
    static char buf[200];

    snprintf(buf, sizeof buf, "%s/%s", g_dir, name);
    return buf;
}

static long pwrite_(int fd, const void *b, long n, long off) { return __sc(SYS_PWRITE64, fd, (long)b, n, off, 0); }
static long statfs_(const char *p, struct statfs *s) { return __sc(SYS_STATFS, (long)p, (long)s, 0, 0, 0); }

/* Writes 16 KiB pieces until the volume says no. Returns the bytes that were accepted; *err is the errno. */
static long fill(int fd, int *err) {
    static unsigned char buf[16384];
    long off = 0;

    memset(buf, 0x5a, sizeof buf);
    for (;;) {
        long n = pwrite_(fd, buf, sizeof buf, off);

        if (n <= 0) { *err = n < 0 ? (int)-n : EIO; return off; }   /* a short write is followed by the error */
        off += n;
    }
}

static long used_by_content(int fd, long size) {
    static unsigned char buf[16384];
    long bad = 0;

    for (long off = 0; off < size; off += (long)sizeof buf) {
        long n = __sc(SYS_PREAD64, fd, (long)buf, (long)sizeof buf, off, 0);

        if (n <= 0) return -1;
        for (long i = 0; i < n; i++) bad += buf[i] != 0x5a;
    }
    return bad;
}

int main(int argc, char **argv) {
    struct statfs a, b, c;
    int err = 0, fd;
    long got;

    if (argc > 1) snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    mkdir(g_dir, 0755);
    CHECK(statfs_(g_dir, &a) == 0 && a.f_type == 0xEF53 && a.f_bfree > 100 && a.f_bfree < 20000);

    fd = open(P("big"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0);
    got = fill(fd, &err);
    CHECK(err == ENOSPC);                                                    /* not EIO, not a short count forever */
    CHECK(got > (long)(a.f_bfree - 64) * (long)a.f_bsize / 2);               /* most of the free space was usable */
    CHECK(statfs_(g_dir, &b) == 0 && b.f_bfree < 64 && b.f_bavail <= b.f_bfree);
    CHECK(fsync(fd) == 0);                                                   /* the data that was accepted is written */
    CHECK(used_by_content(fd, got) == 0);                                    /* and reads back whole */
    {   /* The write that was refused left nothing behind: grown over that place, the file reads zeros there. */
        static unsigned char tail[16384];
        long n, nz = 0;

        CHECK(__sc(SYS_FTRUNCATE, fd, got + (long)sizeof tail, 0, 0, 0) == 0);
        n = __sc(SYS_PREAD64, fd, (long)tail, (long)sizeof tail, got, 0);
        for (long k = 0; k < n; k++) nz += tail[k] != 0;
        CHECK(n == (long)sizeof tail && nz == 0);
        CHECK(__sc(SYS_FTRUNCATE, fd, got, 0, 0, 0) == 0);
    }
    CHECK(pwrite_(fd, "x", 1, got + (1 << 20)) < 0 || 1);                    /* a sparse write far away may fail, must not hang */
    CHECK(__sc(SYS_FTRUNCATE, fd, got / 2, 0, 0, 0) == 0);                   /* shrinking always works */
    close(fd);
    sync();
    CHECK(statfs_(g_dir, &c) == 0 && c.f_bfree > b.f_bfree + (unsigned long)(got / 2 / (long)c.f_bsize) - 8);
    fd = open(P("again"), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);                               /* the freed space can be used again */
    close(fd);
    CHECK(unlink(P("again")) == 0 && unlink(P("big")) == 0);
    sync();
    CHECK(statfs_(g_dir, &c) == 0 && c.f_bfree + 8 >= a.f_bfree);            /* everything came back */

    {                                                                        /* inodes */
        char name[200];
        long made = 0;
        unsigned long start = c.f_ffree;

        for (;; made++) {
            snprintf(name, sizeof name, "%s/i%ld", g_dir, made);
            int f = open(name, O_WRONLY | O_CREAT, 0644);

            if (f < 0) { err = errno; break; }
            close(f);
        }
        CHECK(err == ENOSPC && (unsigned long)made >= start - 2 && (unsigned long)made <= start);
        CHECK(mkdir(P("nodir"), 0755) < 0 && errno == ENOSPC);
        CHECK(symlink("x", P("nolink")) < 0 && errno == ENOSPC);
        CHECK(statfs_(g_dir, &c) == 0 && c.f_ffree == 0);
        snprintf(name, sizeof name, "%s/i0", g_dir);
        CHECK(unlink(name) == 0);
        CHECK(mkdir(P("dir"), 0755) == 0);                                   /* one inode came back */
        CHECK(rmdir(P("dir")) == 0);
        for (long i = 1; i < made; i++) {
            snprintf(name, sizeof name, "%s/i%ld", g_dir, i);
            unlink(name);
        }
        sync();
        CHECK(statfs_(g_dir, &c) == 0 && c.f_ffree + 2 >= start);
    }
    sync();
    return check_report("ext2_full");
}
