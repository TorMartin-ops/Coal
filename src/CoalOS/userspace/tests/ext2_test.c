/* ext2 root: behaviour that differs between file systems. Block-map boundaries and holes, link and symlink
 * kinds, special files, rename rules, permissions, unlink while open, truncation, large directories, name
 * lengths, statfs accounting (also right after a delete that races with a sync), fsync, cached pages of files whose inode left memory. Everything happens below DIR (default /var/ext2_test). */

#include <libc/dirent.h>
#include <libc/errno.h>
#include <libc/fcntl.h>
#include <libc/signal.h>
#include <libc/stdint.h>
#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/sys/statfs.h>
#include <libc/sys/wait.h>
#include <libc/syscall.h>
#include <libc/unistd.h>
#include "check.h"

#define EXT2_MAGIC 0xEF53
#define BLK 4096

static char g_dir[96] = "/var/ext2_test";

static const char *P(const char *name) {
    static char buf[4][200];
    static unsigned n;
    char *b = buf[n++ & 3];

    snprintf(b, 200, "%s/%s", g_dir, name);
    return b;
}

static long mknod_(const char *p, unsigned mode, unsigned long dev) { return __sc(SYS_MKNOD, (long)p, mode, (long)dev, 0, 0); }
static long chown_(const char *p, int u, int g) { return __sc(SYS_CHOWN, (long)p, u, g, 0, 0); }
static long lchown_(const char *p, int u, int g) { return __sc(SYS_LCHOWN, (long)p, u, g, 0, 0); }
static long truncate_(const char *p, long n) { return __sc(SYS_TRUNCATE, (long)p, n, 0, 0, 0); }
static long ftruncate_(int fd, long n) { return __sc(SYS_FTRUNCATE, fd, n, 0, 0, 0); }
static long fdatasync_(int fd) { return __sc(SYS_FDATASYNC, fd, 0, 0, 0, 0); }
static long syncfs_(int fd) { return __sc(SYS_SYNCFS, fd, 0, 0, 0, 0); }
static long pwrite_(int fd, const void *b, long n, long off) { return __sc(SYS_PWRITE64, fd, (long)b, n, off, 0); }
static long pread_(int fd, void *b, long n, long off) { return __sc(SYS_PREAD64, fd, (long)b, n, off, 0); }
static long renameat2_(const char *a, const char *b, unsigned fl) { return __sc(SYS_RENAMEAT2, -100, (long)a, -100, (long)b, fl); }
static long fallocate_(int fd, int mode, long off, long len) { return __sc(SYS_FALLOCATE, fd, mode, off, len, 0); }

static int make(const char *p, const void *data, size_t n) {
    int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);

    if (fd < 0) return -1;
    if (n && write(fd, data, n) != (ssize_t)n) { close(fd); return -1; }
    return close(fd);
}

static long size_of(const char *p) {
    struct stat st;

    return stat(p, &st) ? -1 : st.st_size;
}

static void fillpat(uint8_t *b, size_t n, unsigned seed) {
    for (size_t i = 0; i < n; i++) b[i] = (uint8_t)((i * 131 + seed * 7 + (i >> 8)) & 0xff);
}

static int zeros(const uint8_t *b, size_t n) {
    for (size_t i = 0; i < n; i++) if (b[i]) return 0;
    return 1;
}

static void rm_tree_flat(const char *dir) {
    DIR *d = opendir(dir);
    struct dirent *e;
    char path[300];

    if (!d) return;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
        if (unlink(path) < 0) rmdir(path);
    }
    closedir(d);
}

/* Offsets that straddle every level of the block map: direct, single, double, triple indirect. */
static void test_block_map(void) {
    static uint8_t w[BLK + 100], r[BLK + 100];
    const long offs[] = { 0, 11 * BLK - 50, 12 * BLK - 50, 12 * BLK + 3000, (12 + 1024) * BLK - 50, (12 + 1024) * BLK + 3000,
                          (12 + 1024 + 1024L * 1024) * BLK - 50, (12 + 1024 + 1024L * 1024) * BLK + 5000 };
    int fd = open(P("map"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    struct stat st;

    CHECK(fd >= 0);
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        fillpat(w, 100, i);
        CHECK(pwrite_(fd, w, 100, offs[i]) == 100);
    }
    for (unsigned i = 0; i < sizeof offs / sizeof offs[0]; i++) {
        fillpat(w, 100, i);
        CHECK(pread_(fd, r, 100, offs[i]) == 100 && memcmp(w, r, 100) == 0);
        if (i + 1 < sizeof offs / sizeof offs[0]) CHECK(pread_(fd, r, 40, offs[i] + 100 + 1000) == 40 && zeros(r, 40));      /* a hole behind each piece */
    }
    CHECK(fstat(fd, &st) == 0 && st.st_size == offs[7] + 100);
    CHECK(st.st_blocks * 512 < st.st_size / 100);                                  /* sparse: only the touched blocks */
    CHECK(ftruncate_(fd, offs[2] + 10) == 0 && size_of(P("map")) == offs[2] + 10);
    CHECK(ftruncate_(fd, offs[7] + 4000) == 0);                                    /* growing again: zeros, not old data */
    CHECK(pread_(fd, r, 100, offs[7]) == 100 && zeros(r, 100));
    CHECK(pread_(fd, r, 100, offs[3]) == 100 && zeros(r, 100));
    CHECK(ftruncate_(fd, 0) == 0 && fstat(fd, &st) == 0 && st.st_blocks == 0);
    close(fd);
    CHECK(unlink(P("map")) == 0);
}

static void test_truncate_zeroing(void) {
    static uint8_t b[3 * BLK];
    int fd = open(P("tz"), O_RDWR | O_CREAT | O_TRUNC, 0644);

    memset(b, 0xCC, sizeof b);
    CHECK(fd >= 0 && write(fd, b, sizeof b) == (ssize_t)sizeof b);
    CHECK(ftruncate_(fd, BLK + 100) == 0 && ftruncate_(fd, 3 * BLK) == 0);
    CHECK(pread_(fd, b, 3 * BLK, 0) == 3 * BLK);
    CHECK(b[BLK + 99] == 0xCC && zeros(b + BLK + 100, 2 * BLK - 100));
    close(fd);
    CHECK(truncate_(P("tz"), 10) == 0 && size_of(P("tz")) == 10);
    CHECK(truncate_(P("tz"), -1) < 0);
    unlink(P("tz"));
}

static void test_links(void) {
    struct stat a, b;
    char buf[200], tgt[5000];

    CHECK(make(P("f1"), "data", 4) == 0);
    CHECK(link(P("f1"), P("f2")) == 0 && stat(P("f1"), &a) == 0 && stat(P("f2"), &b) == 0);
    CHECK(a.st_ino == b.st_ino && a.st_nlink == 2);
    CHECK(link(P("f1"), P("f2")) < 0 && errno == EEXIST);
    CHECK(unlink(P("f1")) == 0 && stat(P("f2"), &b) == 0 && b.st_nlink == 1 && b.st_size == 4);
    CHECK(mkdir(P("d"), 0755) == 0 && link(P("d"), P("dl")) < 0 && errno == EPERM);
    CHECK(rmdir(P("d")) == 0);
    /* fast symlink (below 60 bytes), the 60 byte edge, and slow ones */
    const unsigned lens[] = { 1, 59, 60, 61, 255, 1000, 4000 };
    for (unsigned i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        memset(tgt, 'a' + (int)i, lens[i]);
        tgt[lens[i]] = 0;
        snprintf(buf, sizeof buf, "%s/sl%u", g_dir, i);
        CHECK(symlink(tgt, buf) == 0);
        char back[5000];
        ssize_t n = readlink(buf, back, sizeof back);
        CHECK(n == (ssize_t)lens[i] && memcmp(back, tgt, lens[i]) == 0);
        CHECK(lstat(buf, &a) == 0 && S_ISLNK(a.st_mode) && a.st_size == (long)lens[i]);
        CHECK(unlink(buf) == 0);
    }
    CHECK(symlink(P("f2"), P("sl")) == 0 && size_of(P("sl")) == 4);
    CHECK(open(P("sl"), O_RDONLY | 0x20000 /* O_NOFOLLOW */) < 0 && errno == ELOOP);
    unlink(P("sl"));
    unlink(P("f2"));
}

static void test_special(void) {
    struct stat st;

    CHECK(mknod_(P("fifo"), S_IFIFO | 0640, 0) == 0 && stat(P("fifo"), &st) == 0 && (st.st_mode & S_IFMT) == S_IFIFO && (st.st_mode & 0777) == 0640);
    CHECK(mknod_(P("chr"), S_IFCHR | 0600, (1UL << 8) | 3) == 0 && stat(P("chr"), &st) == 0 && S_ISCHR(st.st_mode) && st.st_rdev == ((1UL << 8) | 3));
    CHECK(mknod_(P("blk"), S_IFBLK | 0600, (8UL << 8) | 1) == 0 && stat(P("blk"), &st) == 0 && S_ISBLK(st.st_mode) && st.st_rdev == ((8UL << 8) | 1));
    CHECK(mknod_(P("big"), S_IFCHR | 0600, (300UL << 8) | 70000) == 0 && stat(P("big"), &st) == 0);   /* needs the 32 bit encoding */
    CHECK(mknod_(P("sock"), 0140000 | 0600, 0) == 0 && stat(P("sock"), &st) == 0 && (st.st_mode & S_IFMT) == 0140000);
    CHECK(mknod_(P("fifo"), S_IFIFO | 0600, 0) == -EEXIST);
    CHECK(unlink(P("fifo")) == 0 && unlink(P("chr")) == 0 && unlink(P("blk")) == 0 && unlink(P("big")) == 0 && unlink(P("sock")) == 0);
}

static void test_rename(void) {
    struct stat st;

    CHECK(mkdir(P("r1"), 0755) == 0 && mkdir(P("r1/sub"), 0755) == 0 && mkdir(P("r2"), 0755) == 0);
    CHECK(stat(P("r1"), &st) == 0 && st.st_nlink == 3);
    CHECK(rename(P("r1/sub"), P("r2/moved")) == 0);                                  /* cross-directory: ".." follows */
    CHECK(stat(P("r1"), &st) == 0 && st.st_nlink == 2 && stat(P("r2"), &st) == 0 && st.st_nlink == 3);
    CHECK(stat(P("r2/moved/.."), &st) == 0);
    {
        struct stat up, r2;
        CHECK(stat(P("r2/moved/.."), &up) == 0 && stat(P("r2"), &r2) == 0 && up.st_ino == r2.st_ino);
    }
    CHECK(rename(P("r2"), P("r2/moved/in")) < 0 && errno == EINVAL);                 /* into itself */
    CHECK(make(P("r1/file"), "x", 1) == 0);
    CHECK(rename(P("r1/file"), P("r2/moved")) < 0 && errno == EISDIR);
    CHECK(rename(P("r2/moved"), P("r1/file")) < 0 && errno == ENOTDIR);
    CHECK(make(P("r2/moved/occupied"), "x", 1) == 0);
    CHECK(rename(P("r1"), P("r2/moved")) < 0 && errno == ENOTEMPTY);
    CHECK(make(P("a"), "AAA", 3) == 0 && make(P("b"), "BB", 2) == 0);
    CHECK(rename(P("a"), P("b")) == 0 && size_of(P("b")) == 3 && size_of(P("a")) < 0);   /* replaces */
    CHECK(make(P("a"), "AAA", 3) == 0 && renameat2_(P("a"), P("b"), 1) == -EEXIST);   /* RENAME_NOREPLACE */
    CHECK(rename(P("a"), P("a")) == 0 && size_of(P("a")) == 3);
    CHECK(link(P("a"), P("a2")) == 0 && rename(P("a"), P("a2")) == 0 && size_of(P("a")) == 3);    /* same inode: no-op */
    unlink(P("a")); unlink(P("a2")); unlink(P("b"));
    unlink(P("r2/moved/occupied"));
    CHECK(rmdir(P("r2/moved")) == 0 && rmdir(P("r2")) == 0 && unlink(P("r1/file")) == 0 && rmdir(P("r1")) == 0);
}

static void test_unlink_open(void) {
    static uint8_t b[10 * BLK], r[10 * BLK];
    struct statfs s0, s1, s2;
    int fd;

    CHECK(statfs(g_dir, &s0) == 0);
    fillpat(b, sizeof b, 3);
    fd = open(P("ghost"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, b, sizeof b) == (ssize_t)sizeof b);
    CHECK(unlink(P("ghost")) == 0 && size_of(P("ghost")) < 0);
    CHECK(statfs(g_dir, &s1) == 0 && s1.f_bfree <= s0.f_bfree - 10);                 /* blocks stay while it is open */
    CHECK(pread_(fd, r, sizeof r, 0) == (long)sizeof r && memcmp(b, r, sizeof b) == 0);
    CHECK(pwrite_(fd, "Z", 1, 5) == 1 && pread_(fd, r, 1, 5) == 1 && r[0] == 'Z');
    close(fd);
    CHECK(statfs(g_dir, &s2) == 0 && s2.f_bfree >= s0.f_bfree - 1);                  /* the last close frees them */
    CHECK(s2.f_ffree >= s0.f_ffree);
}

static void test_permissions(void) {
    static const char *msg = "secret";
    pid_t pid;
    int st;

    CHECK(make(P("perm"), msg, 6) == 0 && chmod(P("perm"), 0600) == 0 && chown_(P("perm"), 1000, 1000) == 0);
    CHECK(mkdir(P("pd"), 0700) == 0 && chown_(P("pd"), 1000, 1000) == 0);
    CHECK(make(P("pd/inner"), "i", 1) == 0);
    CHECK(chmod(P("perm"), 04755) == 0);
    {
        struct stat s;
        CHECK(stat(P("perm"), &s) == 0 && (s.st_mode & 07777) == 04755 && s.st_uid == 1000);
    }
    CHECK(chmod(P("perm"), 0600) == 0);
    pid = fork();
    if (pid == 0) {
        int fail = 0;
        long r;
        if (__sc(SYS_SETGID, 2000, 0, 0, 0, 0) || __sc(SYS_SETUID, 2000, 0, 0, 0, 0)) _exit(90);
        if (open(P("perm"), O_RDONLY) >= 0 || errno != EACCES) fail |= 1;
        if (open(P("pd/inner"), O_RDONLY) >= 0 || errno != EACCES) fail |= 2;
        if (mkdir(P("pd/x"), 0755) == 0) fail |= 4;
        if (chmod(P("perm"), 0777) == 0 || errno != EPERM) fail |= 8;
        if (unlink(P("pd/inner")) == 0) fail |= 16;
        r = chown_(P("perm"), 2000, 2000);
        if (r == 0) fail |= 32;
        if (open(P("newfile_by_user"), O_CREAT | O_WRONLY, 0644) < 0) fail |= 64;
        _exit(fail);
    }
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && (st & 0x7f) == 0 && ((st >> 8) & 0xff) == 0);
    if (((st >> 8) & 0xff) != 0) printf("ext2_test: permission child failed with bits %d\n", (st >> 8) & 0xff);
    {
        struct stat s;
        CHECK(stat(P("newfile_by_user"), &s) == 0 && s.st_uid == 2000 && s.st_gid == 2000);
    }
    /* writes by a non-owner clear the setuid bit */
    CHECK(make(P("suid"), "abc", 3) == 0 && chmod(P("suid"), 06777) == 0);
    pid = fork();
    if (pid == 0) {
        if (__sc(SYS_SETUID, 3000, 0, 0, 0, 0)) _exit(90);
        int fd = open(P("suid"), O_WRONLY);
        _exit(fd >= 0 && write(fd, "x", 1) == 1 ? 0 : 1);
    }
    CHECK(pid > 0 && waitpid(pid, &st, 0) == pid && ((st >> 8) & 0xff) == 0);
    {
        struct stat s;
        CHECK(stat(P("suid"), &s) == 0 && (s.st_mode & 06000) == 0);
    }
    unlink(P("suid")); unlink(P("newfile_by_user")); unlink(P("pd/inner")); rmdir(P("pd")); unlink(P("perm"));
}

static void test_names_and_dirs(void) {
    char name[300], path[400];
    struct stat st;
    DIR *d;
    struct dirent *e;
    int seen = 0;

    memset(name, 'n', 255);
    name[255] = 0;
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    CHECK(make(path, "x", 1) == 0 && stat(path, &st) == 0);
    memset(name, 'n', 256);
    name[256] = 0;
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    CHECK(open(path, O_CREAT | O_WRONLY, 0644) < 0 && errno == ENAMETOOLONG);
    memset(name, 'n', 255);
    name[255] = 0;
    snprintf(path, sizeof path, "%s/%s", g_dir, name);
    CHECK(unlink(path) == 0);

    CHECK(mkdir(P("big"), 0755) == 0);
    for (int i = 0; i < 700; i++) {                                   /* several directory blocks */
        snprintf(path, sizeof path, "%s/big/entry_with_a_longish_name_%04d", g_dir, i);
        CHECK(make(path, &i, sizeof i) == 0);
    }
    d = opendir(P("big"));
    CHECK(d != NULL);
    while (d && (e = readdir(d))) if (strncmp(e->d_name, "entry_", 6) == 0) seen++;
    if (d) closedir(d);
    CHECK(seen == 700);
    for (int i = 0; i < 700; i += 2) {
        snprintf(path, sizeof path, "%s/big/entry_with_a_longish_name_%04d", g_dir, i);
        CHECK(unlink(path) == 0);
    }
    for (int i = 0; i < 100; i++) {                                   /* freed space is reused */
        snprintf(path, sizeof path, "%s/big/x%d", g_dir, i);
        CHECK(make(path, "y", 1) == 0);
    }
    CHECK(stat(P("big"), &st) == 0 && st.st_size % BLK == 0);
    rm_tree_flat(P("big"));
    CHECK(rmdir(P("big")) == 0);
    CHECK(mkdir(P("e"), 0755) == 0 && rmdir(P("e/.")) < 0 && rmdir(P("e")) == 0);
    CHECK(rmdir(P("nope")) < 0 && errno == ENOENT);
    CHECK(make(P("notdir"), "", 0) == 0 && open(P("notdir/x"), O_RDONLY) < 0 && errno == ENOTDIR);
    CHECK(rmdir(P("notdir")) < 0 && errno == ENOTDIR);
    CHECK(unlink(P("notdir")) == 0);
    CHECK(mkdir(P("e2"), 0755) == 0 && unlink(P("e2")) < 0 && errno == EISDIR && rmdir(P("e2")) == 0);
}

/* After a failed statfs check: the two samples, so that the log of a failure says which counter moved and by how much.
 * `before` is the failure count taken right before that check, so that a failure of any other check prints nothing. */
static void statfs_note(const char *when, const struct statfs *a, const struct statfs *b, int before) {
    if (g_failures == before) return;
    printf("  statfs %s: free blocks %ld -> %ld (change %ld), free inodes %ld -> %ld (change %ld)\n", when, (long)a->f_bfree,
           (long)b->f_bfree, (long)b->f_bfree - (long)a->f_bfree, (long)a->f_ffree, (long)b->f_ffree,
           (long)b->f_ffree - (long)a->f_ffree);
}

static void test_statfs_and_sync(void) {
    struct statfs a, b;
    static uint8_t buf[64 * BLK];
    int fd, before;

    CHECK(statfs(g_dir, &a) == 0 && a.f_type == EXT2_MAGIC && a.f_bsize == BLK && a.f_namelen == 255);
    CHECK(a.f_bfree <= a.f_blocks && a.f_bavail <= a.f_bfree && a.f_ffree <= a.f_files);
    fd = open(P("sync"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    memset(buf, 7, sizeof buf);
    CHECK(fd >= 0 && write(fd, buf, sizeof buf) == (ssize_t)sizeof buf);
    CHECK(fsync(fd) == 0 && fdatasync_(fd) == 0 && syncfs_(fd) == 0);
    sync();
    before = g_failures;
    CHECK(statfs(g_dir, &b) == 0 && a.f_bfree - b.f_bfree >= 64 && a.f_bfree - b.f_bfree <= 70 && a.f_ffree - b.f_ffree == 1);
    statfs_note("with the 64-block file", &a, &b, before);
    CHECK(fallocate_(fd, 0, 0, 100 * BLK) == 0 || fallocate_(fd, 0, 0, 100 * BLK) == -EOPNOTSUPP);
    close(fd);
    CHECK(unlink(P("sync")) == 0);
    before = g_failures;
    CHECK(statfs(g_dir, &b) == 0 && b.f_bfree == a.f_bfree && b.f_ffree == a.f_ffree);
    statfs_note("after its unlink", &a, &b, before);
}

/* The space of a deleted file is free when the call that took its last name, or closed its last descriptor, returns: also
 * while a sync is writing the file. A sync holds the files of the write command it is building until the disk has it; a
 * file deleted in that time used to be freed later, by the sync, and a statfs right after the unlink did not see the space.
 * A child syncs all the time; the parent makes a few small files, deletes them and compares the free counts, many times.
 * The last name goes in each of the ways that can free a file: unlink of a closed file, unlink while it is open (the
 * close frees it), unlink of the second of two hard links, and a rename that replaces the file. */
static void test_delete_frees_at_once(void) {
    enum { FILES = 4, ROUNDS = 300 };
    static uint8_t data[BLK];
    struct statfs a, b;
    char path[160], other[160];
    int fds[FILES], late = 0, st, pid;

    CHECK(mkdir(P("gone"), 0755) == 0);
    memset(data, 9, sizeof data);
    sync();
    pid = fork();
    if (pid == 0) for (;;) sync();
    CHECK(pid > 0);
    for (int round = -1; round < ROUNDS; round++) {         /* round -1 gives the directory its block and is not measured */
        int ok = statfs(g_dir, &a) == 0;

        for (int k = 0; k < FILES; k++) {
            snprintf(path, sizeof path, "%s/gone/file_%d", g_dir, k);
            fds[k] = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
            ok = ok && fds[k] >= 0 && write(fds[k], data, sizeof data) == (ssize_t)sizeof data;
            if (k % 2 && fds[k] >= 0) { close(fds[k]); fds[k] = -1; }       /* every other one stays open over its unlink */
            snprintf(other, sizeof other, "%s/gone/link_%d", g_dir, k);
            if (k == 1) ok = ok && link(path, other) == 0;                  /* file_1 has two names */
        }
        for (int k = 0; k < FILES; k++) {
            snprintf(path, sizeof path, "%s/gone/file_%d", g_dir, k);
            snprintf(other, sizeof other, "%s/gone/link_%d", g_dir, k);
            if (k == 1) ok = ok && unlink(other) == 0;                      /* frees nothing: file_1 keeps a name */
            if (k == 3) ok = ok && make(other, data, sizeof data) == 0 && rename(other, path) == 0;    /* replaces file_3 */
            ok = ok && unlink(path) == 0;
            if (fds[k] >= 0) close(fds[k]);
        }
        CHECK(ok && statfs(g_dir, &b) == 0);
        if (round < 0 || (b.f_bfree == a.f_bfree && b.f_ffree == a.f_ffree)) continue;
        if (!late++) printf("  round %d: %d files made and deleted, but free blocks %ld -> %ld (change %ld), free inodes %ld -> %ld (change %ld)\n",
                            round, FILES, (long)a.f_bfree, (long)b.f_bfree, (long)b.f_bfree - (long)a.f_bfree, (long)a.f_ffree,
                            (long)b.f_ffree, (long)b.f_ffree - (long)a.f_ffree);
    }
    CHECK(late == 0);
    CHECK(kill(pid, SIGKILL) == 0 && waitpid(pid, &st, 0) == pid);
    CHECK(rmdir(P("gone")) == 0);
}

/* 1 when the free counts equal *a; otherwise prints both and returns 0. */
static int frees_back(const struct statfs *a, const char *when) {
    struct statfs b;

    if (statfs(g_dir, &b) != 0) return 0;
    if (b.f_bfree == a->f_bfree && b.f_ffree == a->f_ffree) return 1;
    printf("  %s: free blocks %ld -> %ld (change %ld), free inodes %ld -> %ld (change %ld)\n", when, (long)a->f_bfree,
           (long)b.f_bfree, (long)b.f_bfree - (long)a->f_bfree, (long)a->f_ffree, (long)b.f_ffree, (long)b.f_ffree - (long)a->f_ffree);
    return 0;
}

/* 1 when the file's inode is still counted as used (one fewer free inode than *a). */
static int still_held(const struct statfs *a) {
    struct statfs b;

    return statfs(g_dir, &b) == 0 && b.f_ffree == a->f_ffree - 1 && b.f_bfree < a->f_bfree;
}

/* The other holders of a deleted file. Its space is free when the last of them lets go, not at some later sync or flusher
 * tick: a descriptor that a forked child closes last, a shared and a private mapping unmapped after the unlink, and a
 * program running from the file, measured after it has exited (as `rm prog; kill it; wait; df` on Linux). O_TMPFILE is
 * refused, so it creates no such file. */
static void test_delete_holders(void) {
    static uint8_t data[4 * BLK];
    struct statfs a;
    int fd, st, pid, p[2], q[2];
    char c = 0;

    fillpat(data, sizeof data, 11);
    CHECK(open(g_dir, O_RDWR | 020000000 | O_DIRECTORY, 0600) < 0 && errno == EOPNOTSUPP);   /* O_TMPFILE */

    /* a descriptor shared with a forked child, which closes it last */
    CHECK(statfs(g_dir, &a) == 0 && pipe(p) == 0);
    fd = open(P("shared"), O_RDWR | O_CREAT | O_TRUNC, 0644);
    CHECK(fd >= 0 && write(fd, data, sizeof data) == (ssize_t)sizeof data);
    pid = fork();
    if (pid == 0) {
        close(p[1]);
        if (read(p[0], &c, 1) != 1) _exit(2);
        close(fd);
        _exit(frees_back(&a, "a forked child closed the last descriptor") ? 0 : 1);
    }
    close(p[0]);
    close(fd);
    CHECK(pid > 0 && unlink(P("shared")) == 0 && still_held(&a));
    CHECK(write(p[1], "x", 1) == 1 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    close(p[1]);

    /* mappings that outlive the descriptor and the name */
    for (int shared = 0; shared < 2; shared++) {
        long m;

        CHECK(statfs(g_dir, &a) == 0);
        fd = open(P("mapped"), O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0 && write(fd, data, sizeof data) == (ssize_t)sizeof data);
        m = __sc6(SYS_MMAP, 0, sizeof data, 1 /* PROT_READ */, shared ? 1 : 2 /* MAP_SHARED : MAP_PRIVATE */, fd, 0);
        CHECK(m > 0 && ((volatile uint8_t *)m)[BLK + 5] == data[BLK + 5]);
        close(fd);
        CHECK(unlink(P("mapped")) == 0 && still_held(&a));
        CHECK(m > 0 && ((volatile uint8_t *)m)[3 * BLK] == data[3 * BLK]);
        CHECK(m > 0 && __sc(SYS_MUNMAP, m, sizeof data, 0, 0, 0) == 0);
        CHECK(frees_back(&a, shared ? "after munmap of a shared mapping" : "after munmap of a private mapping"));
    }

    /* a running program whose file is deleted: a copy of this one, which waits on a pipe (see main, --hold) */
    {
        static uint8_t prog[256 * 1024];
        int in = open("/usr/bin/ext2_test", O_RDONLY), out;
        ssize_t n = in >= 0 ? read(in, prog, sizeof prog) : -1;
        char *argv[] = { "ext2_test", "--hold", NULL };

        if (in >= 0) close(in);
        CHECK(n > 0 && n < (ssize_t)sizeof prog);
        CHECK(statfs(g_dir, &a) == 0 && pipe(p) == 0 && pipe(q) == 0);
        out = open(P("prog"), O_WRONLY | O_CREAT | O_TRUNC, 0755);
        CHECK(out >= 0 && write(out, prog, (size_t)n) == n && close(out) == 0);
        pid = fork();
        if (pid == 0) {
            dup2(p[0], 0);
            dup2(q[1], 1);
            close(p[0]); close(p[1]); close(q[0]); close(q[1]);
            execv(P("prog"), argv);
            _exit(127);
        }
        close(p[0]);
        close(q[1]);
        CHECK(pid > 0 && read(q[0], &c, 1) == 1 && c == 'r');        /* it runs from the file */
        CHECK(unlink(P("prog")) == 0 && still_held(&a));
        close(p[1]);                                                 /* it reads end of file and exits */
        CHECK(waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
        close(q[0]);
        CHECK(frees_back(&a, "after the program running from a deleted file exited"));
    }
}

static void test_times_and_modes(void) {
    struct stat a, b;
    int fd;

    CHECK(make(P("t"), "1234", 4) == 0 && stat(P("t"), &a) == 0);
    CHECK(umask(077) == 022);
    CHECK(make(P("um"), "u", 1) == 0 && stat(P("um"), &b) == 0 && (b.st_mode & 0777) == 0600);
    umask(022);
    unlink(P("um"));
    fd = open(P("t"), O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "5678", 4) == 4);
    close(fd);
    CHECK(stat(P("t"), &b) == 0 && b.st_size == 8 && b.st_mtime >= a.st_mtime && b.st_ctime >= a.st_ctime);
    CHECK(chmod(P("t"), 0444) == 0 && stat(P("t"), &b) == 0 && (b.st_mode & 07777) == 0444);
    CHECK(lchown_(P("t"), 5, 6) == 0 && stat(P("t"), &b) == 0 && b.st_uid == 5 && b.st_gid == 6);
    unlink(P("t"));
}

#define XATTR_CREATE 1
#define XATTR_REPLACE 2

static long sc_errno(long r) {
    if (r < 0) { errno = (int)-r; return -1; }
    return r;
}
static long setx(const char *path, const char *name, const void *v, long n, int flags) {
    return sc_errno(__sc(SYS_SETXATTR, (long)path, (long)name, (long)v, n, flags));
}
static long getx(const char *path, const char *name, void *v, long n) {
    return sc_errno(__sc(SYS_GETXATTR, (long)path, (long)name, (long)v, n, 0));
}
static long remx(const char *path, const char *name) { return sc_errno(__sc(SYS_REMOVEXATTR, (long)path, (long)name, 0, 0, 0)); }

/* Extended attributes live in one block per inode: set, replace, list, remove, the size limit, and no leak. */
static void test_xattr(void) {
    struct statfs a, b;
    static char big[BLK + 64], list[256];
    char v[64];
    long n;

    CHECK(make(P("x"), "data", 4) == 0);
    CHECK(statfs(g_dir, &a) == 0);
    CHECK(setx(P("x"), "user.one", "first", 5, 0) == 0);
    CHECK(setx(P("x"), "user.two", "2", 1, XATTR_CREATE) == 0);
    CHECK(setx(P("x"), "user.two", "x", 1, XATTR_CREATE) < 0 && errno == EEXIST);
    CHECK(setx(P("x"), "user.none", "x", 1, XATTR_REPLACE) < 0 && errno == ENODATA);
    CHECK(getx(P("x"), "user.one", v, sizeof v) == 5 && !memcmp(v, "first", 5));
    CHECK(setx(P("x"), "user.one", "replaced!", 9, 0) == 0);
    CHECK(getx(P("x"), "user.one", v, sizeof v) == 9 && !memcmp(v, "replaced!", 9));
    CHECK(setx(P("x"), "security.sel", "s", 1, 0) == 0);
    n = __sc(SYS_LISTXATTR, (long)P("x"), (long)list, sizeof list, 0, 0);
    CHECK(n == (long)(sizeof "user.one" + sizeof "user.two" + sizeof "security.sel"));
    CHECK(statfs(g_dir, &b) == 0 && b.f_bfree + 1 == a.f_bfree);            /* the attributes cost one block */
    memset(big, 'v', sizeof big);
    CHECK(setx(P("x"), "user.big", big, sizeof big, 0) < 0 && errno == ENOSPC);   /* more than the block holds */
    CHECK(getx(P("x"), "user.big", v, sizeof v) < 0 && errno == ENODATA);
    CHECK(getx(P("x"), "user.one", v, sizeof v) == 9);                     /* and nothing else changed */
    CHECK(setx(P("x"), "user.big", big, 3000, 0) == 0 && getx(P("x"), "user.big", big, sizeof big) == 3000);
    CHECK(remx(P("x"), "user.big") == 0);
    CHECK(remx(P("x"), "user.one") == 0);
    CHECK(remx(P("x"), "user.two") == 0);
    CHECK(remx(P("x"), "security.sel") == 0);
    sync();
    CHECK(statfs(g_dir, &b) == 0 && b.f_bfree == a.f_bfree);                /* the last removal gave the block back */
    CHECK(setx(P("x"), "user.again", "1", 1, 0) == 0 && unlink(P("x")) == 0);
    sync();
    CHECK(statfs(g_dir, &b) == 0 && b.f_bfree == a.f_bfree + 1);            /* unlink frees the file's data block and the attribute block */
}

/* Makes and removes enough names to push every unused dentry off the cache's list when the list is short
 * (guest/ext2_test_evict boots with coal.dcache=16): the inodes of closed files then leave memory. */
static void churn(void) {
    char path[200];

    for (int i = 0; i < 48; i++) {
        snprintf(path, sizeof path, "%s/churn%d", g_dir, i);
        CHECK(make(path, "", 0) == 0);
    }
    for (int i = 0; i < 48; i++) {
        snprintf(path, sizeof path, "%s/churn%d", g_dir, i);
        CHECK(unlink(path) == 0);
    }
}

/* A file's cached pages outlive its in-memory inode. What was written and not yet synced must still be there when the
 * file is opened again, a truncate or an unlink in between must take the pages with it, and a new file that gets the
 * inode number must not see them. */
static void test_evicted_pages(void) {
    static uint8_t want[3 * BLK + 100], got[4 * BLK];
    int fd;

    fillpat(want, sizeof want, 77);
    CHECK(make(P("ev"), want, sizeof want) == 0);           /* dirty pages, never synced */
    churn();
    fd = open(P("ev"), O_RDWR);
    CHECK(fd >= 0 && read(fd, got, sizeof got) == (ssize_t)sizeof want && !memcmp(got, want, sizeof want));
    CHECK(pwrite_(fd, "Z", 1, BLK + 7) == 1);               /* a partial write into a page of the earlier life */
    close(fd);
    want[BLK + 7] = 'Z';
    churn();
    sync();                                                 /* the sync writes pages whose inode is not in memory */
    churn();
    fd = open(P("ev"), O_RDONLY);
    CHECK(fd >= 0 && read(fd, got, sizeof got) == (ssize_t)sizeof want && !memcmp(got, want, sizeof want));
    close(fd);
    churn();
    CHECK(truncate_(P("ev"), BLK + BLK / 2) == 0);          /* cuts pages that only the cache knows about */
    churn();
    CHECK(truncate_(P("ev"), 3 * BLK) == 0);
    churn();
    fd = open(P("ev"), O_RDONLY);
    CHECK(fd >= 0 && read(fd, got, sizeof got) == 3 * BLK && !memcmp(got, want, BLK + BLK / 2));
    CHECK(zeros(got + BLK + BLK / 2, 3 * BLK - (BLK + BLK / 2)));
    close(fd);
    churn();
    CHECK(unlink(P("ev")) == 0);
    sync();                                                 /* a freed inode number is handed out again after the sync */
    for (int i = 0; i < 8; i++) {                           /* one of these gets the number of the file just removed */
        char name[16];

        snprintf(name, sizeof name, "ev%d", i);
        fd = open(P(name), O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(fd >= 0 && ftruncate_(fd, 3 * BLK) == 0);
        CHECK(pread_(fd, got, 3 * BLK, 0) == 3 * BLK && zeros(got, 3 * BLK));
        close(fd);
    }
    for (int i = 0; i < 8; i++) {
        char name[16];

        snprintf(name, sizeof name, "ev%d", i);
        CHECK(unlink(P(name)) == 0);
    }
}

int main(int argc, char **argv) {
    struct statfs sf;

    if (argc > 1 && !strcmp(argv[1], "--hold")) {           /* test_delete_holders: run, say so, wait for end of file */
        char c;

        return write(1, "r", 1) == 1 && read(0, &c, 1) == 0 ? 0 : 1;
    }
    if (argc > 1) snprintf(g_dir, sizeof g_dir, "%s", argv[1]);
    mkdir(g_dir, 0755);
    chmod(g_dir, 0777);                                     /* the permission test creates files as an ordinary user */
    if (statfs(g_dir, &sf) != 0 || sf.f_type != EXT2_MAGIC) {
        printf("ext2_test: %s is not on ext2\n", g_dir);
        return 1;
    }
    test_block_map();
    test_truncate_zeroing();
    test_links();
    test_special();
    test_rename();
    test_unlink_open();
    test_permissions();
    test_names_and_dirs();
    test_statfs_and_sync();
    test_delete_frees_at_once();
    test_delete_holders();
    test_times_and_modes();
    test_xattr();
    test_evicted_pages();
    return check_report("ext2_test");
}
