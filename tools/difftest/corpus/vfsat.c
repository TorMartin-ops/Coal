/* Directory descriptors: *at calls, AT_EMPTY_PATH, O_PATH, fchdir, statx, rename flags, utimensat. */
#include "trace.h"

#ifndef AT_EMPTY_PATH
#define AT_EMPTY_PATH 0x1000
#endif
#define FSTATAT(label, dfd, path, flags) do { struct kstat_ s_; memset(&s_, 0xa5, sizeof s_); \
    stshow_(label, K(SYS_newfstatat, dfd, path, &s_, flags), &s_); } while (0)

struct statx_ { uint32_t mask, blksize; uint64_t attr; uint32_t nlink, uid, gid; uint16_t mode, pad; uint64_t ino, size, blocks, amask;
                int64_t ats; uint32_t atn; int32_t p1; int64_t bts; uint32_t btn; int32_t p2; int64_t cts; uint32_t ctn; int32_t p3;
                int64_t mts; uint32_t mtn; int32_t p4; uint32_t rmaj, rmin, dmaj, dmin; uint64_t rest[14]; };

static void tshow(const char *label, const char *path) {
    struct kstat_ s;
    long r = K(SYS_stat, path, &s);

    if (r < 0) tr(label, r, NULL); else tr(label, r, "atime=%ld.%09ld mtime=%ld.%09ld", (long)s.at, (long)s.atn, (long)s.mt, (long)s.mtn);
}

int main(void) {
    char buf[128];
    struct kstat_ s;
    struct statx_ x;

    init();
    scratch("vfsat");
    R("mkdir(d)", K(SYS_mkdir, "d", 0755));
    long dfd = R("open(d O_DIRECTORY)", K(SYS_open, "d", O_RDONLY | O_DIRECTORY) >= 0 ? 0 : -1);
    dfd = K(SYS_open, "d", O_RDONLY | O_DIRECTORY);
    long fd = R("openat(dirfd,f)", K(SYS_openat, dfd, "f", O_CREAT | O_RDWR | O_EXCL, 0644) >= 0 ? 0 : -1);
    fd = K(SYS_openat, dfd, "f", O_RDWR);
    R("write(f)", K(SYS_write, fd, "hello", 5));
    R("openat(dirfd,f excl)", K(SYS_openat, dfd, "f", O_CREAT | O_EXCL | O_RDWR, 0644));
    R("openat(dirfd,absolute)", K(SYS_openat, 999, "/tmp", O_RDONLY | O_DIRECTORY) >= 0 ? 0 : -1);
    R("openat(bad dirfd)", K(SYS_openat, 999, "f", O_RDONLY));
    R("openat(file as dirfd)", K(SYS_openat, fd, "f", O_RDONLY));
    R("openat(O_CREAT|O_DIRECTORY)", K(SYS_openat, dfd, "q", O_CREAT | O_DIRECTORY, 0644));
    R("openat(AT_FDCWD,d/f)", K(SYS_openat, AT_FDCWD, "d/f", O_RDONLY) >= 0 ? 0 : -1);

    FSTATAT("newfstatat(dfd,f)", dfd, "f", 0);
    FSTATAT("newfstatat(AT_FDCWD,d/f)", AT_FDCWD, "d/f", 0);
    FSTATAT("newfstatat(dfd,empty)", dfd, "", AT_EMPTY_PATH);
    FSTATAT("newfstatat(fd,empty)", fd, "", AT_EMPTY_PATH);
    FSTATAT("newfstatat(dfd,empty no flag)", dfd, "", 0);
    FSTATAT("newfstatat(fd,x)", fd, "x", 0);
    FSTATAT("newfstatat(bad fd,x)", 999, "x", 0);
    FSTATAT("newfstatat(bad flags)", dfd, "f", 0x40000);
    FSTATAT("newfstatat(missing)", dfd, "missing", 0);

    R("linkat(fd,empty,AT_EMPTY_PATH)", K(SYS_linkat, fd, "", dfd, "elink", 0x1000));
    FSTATAT("newfstatat(elink)", dfd, "elink", 0);
    R("linkat(fd,empty,AT_EMPTY_PATH exists)", K(SYS_linkat, fd, "", dfd, "elink", 0x1000));
    R("linkat(fd,empty,no flag)", K(SYS_linkat, fd, "", dfd, "elink2", 0));
    R("linkat(bad fd,empty)", K(SYS_linkat, 999, "", dfd, "elink2", 0x1000));
    R("linkat(dir fd,empty)", K(SYS_linkat, dfd, "", dfd, "elink2", 0x1000));
    R("mkdirat(sub)", K(SYS_mkdirat, dfd, "sub", 0755));
    R("mkdirat(sub again)", K(SYS_mkdirat, dfd, "sub", 0755));
    R("mknodat(fifo)", K(SYS_mknodat, dfd, "fifo", 010644, 0));
    FSTATAT("newfstatat(fifo)", dfd, "fifo", 0);
    R("mknodat(reg)", K(SYS_mknodat, dfd, "reg", 0100644, 0));
    R("mknodat(dir type)", K(SYS_mknodat, dfd, "nd", 040755, 0));
    R("symlinkat(f)", K(SYS_symlinkat, "f", dfd, "ln"));
    R("symlinkat(exists)", K(SYS_symlinkat, "f", dfd, "ln"));
    R("symlinkat(empty target)", K(SYS_symlinkat, "", dfd, "ln2"));
    R("readlinkat(ln)", K(SYS_readlinkat, dfd, "ln", buf, sizeof buf));
    NOTE("readlinkat text: %.1s", buf);
    R("readlinkat(short)", K(SYS_readlinkat, dfd, "ln", buf, 1));
    R("readlinkat(not a link)", K(SYS_readlinkat, dfd, "f", buf, sizeof buf));
    R("readlinkat(zero size)", K(SYS_readlinkat, dfd, "ln", buf, 0));
    FSTATAT("newfstatat(ln follows)", dfd, "ln", 0);
    FSTATAT("newfstatat(ln nofollow)", dfd, "ln", AT_SYMLINK_NOFOLLOW);
    FSTATAT("newfstatat(ln/ trailing slash)", dfd, "ln/", 0);
    R("openat(ln O_NOFOLLOW)", K(SYS_openat, dfd, "ln", O_RDONLY | O_NOFOLLOW));
    R("openat(f O_DIRECTORY)", K(SYS_openat, dfd, "f", O_RDONLY | O_DIRECTORY));
    R("openat(f/ trailing slash)", K(SYS_openat, dfd, "f/", O_RDONLY));
    long pfd = K(SYS_openat, dfd, "ln", O_PATH | O_NOFOLLOW);
    R("openat(ln O_PATH|O_NOFOLLOW)", pfd >= 0 ? 0 : pfd);
    FSTATAT("newfstatat(O_PATH link, empty)", pfd, "", AT_EMPTY_PATH);
    R("readlinkat(O_PATH link, empty)", K(SYS_readlinkat, pfd, "", buf, sizeof buf));
    R("close(O_PATH)", K(SYS_close, pfd));

    R("linkat(f -> hard)", K(SYS_linkat, dfd, "f", dfd, "hard", 0));
    FSTATAT("newfstatat(hard nlink)", dfd, "hard", 0);
    R("linkat(exists)", K(SYS_linkat, dfd, "f", dfd, "hard", 0));
    R("linkat(missing)", K(SYS_linkat, dfd, "nothing", dfd, "hard2", 0));
    R("linkat(dir)", K(SYS_linkat, AT_FDCWD, "d", dfd, "dirlink", 0));
    R("linkat(ln follow)", K(SYS_linkat, dfd, "ln", dfd, "hl", AT_SYMLINK_FOLLOW));
    FSTATAT("newfstatat(hl type)", dfd, "hl", AT_SYMLINK_NOFOLLOW);
    R("linkat(bad flags)", K(SYS_linkat, dfd, "f", dfd, "hz", 0x8000));
    R("unlinkat(hard)", K(SYS_unlinkat, dfd, "hard", 0));
    R("unlinkat(sub no flag)", K(SYS_unlinkat, dfd, "sub", 0));
    R("unlinkat(f AT_REMOVEDIR)", K(SYS_unlinkat, dfd, "f", AT_REMOVEDIR));
    R("unlinkat(bad flags)", K(SYS_unlinkat, dfd, "f", 1));

    R("renameat(f -> g)", K(SYS_renameat, dfd, "f", dfd, "g"));
    FSTATAT("newfstatat(g after rename)", dfd, "g", 0);
    R("renameat2(NOREPLACE exists)", K(SYS_renameat2, dfd, "g", dfd, "reg", 1));
    R("renameat2(NOREPLACE free)", K(SYS_renameat2, dfd, "g", dfd, "fresh", 1));
    R("renameat2(EXCHANGE)", K(SYS_renameat2, dfd, "fresh", dfd, "reg", 2));
    FSTATAT("newfstatat(fresh after exchange)", dfd, "fresh", 0);
    FSTATAT("newfstatat(reg after exchange)", dfd, "reg", 0);
    R("renameat2(EXCHANGE missing)", K(SYS_renameat2, dfd, "fresh", dfd, "absent", 2));
    R("renameat2(EXCHANGE+NOREPLACE)", K(SYS_renameat2, dfd, "fresh", dfd, "reg", 3));
    R("renameat2(bad flag)", K(SYS_renameat2, dfd, "fresh", dfd, "reg", 0x100));
    R("renameat(dir into itself)", K(SYS_renameat, AT_FDCWD, "d", dfd, "sub/d"));
    R("renameat(dir over file)", K(SYS_renameat, dfd, "sub", dfd, "reg"));
    R("renameat(file over dir)", K(SYS_renameat, dfd, "reg", dfd, "sub"));
    R("renameat(same name)", K(SYS_renameat, dfd, "reg", dfd, "reg"));
    R("renameat(trailing slash on file)", K(SYS_renameat, dfd, "reg/", dfd, "reg2"));

    R("fchmodat(reg 0600)", K(SYS_fchmodat, dfd, "reg", 0600));
    {
        struct kstat_ t;
        long r = K(SYS_newfstatat, dfd, "reg", &t, 0);
        tr("newfstatat(reg mode)", r, "mode=%04o", t.mode & 07777);
    }
    R("fchmodat(missing)", K(SYS_fchmodat, dfd, "nothing", 0600));
    R("fchownat(reg 1:2)", K(SYS_fchownat, dfd, "reg", 1, 2, 0));
    FSTATAT("newfstatat(reg owner)", dfd, "reg", 0);
    R("fchownat(-1 -1)", K(SYS_fchownat, dfd, "reg", -1, -1, 0));
    R("fchownat(bad flags)", K(SYS_fchownat, dfd, "reg", 0, 0, 0x8000));
    R("faccessat(reg R_OK)", K(SYS_faccessat, dfd, "reg", 4));
    R("faccessat(missing)", K(SYS_faccessat, dfd, "nothing", 0));
    R("faccessat(bad mode)", K(SYS_faccessat, dfd, "reg", 8));
    R("faccessat(bad dirfd)", K(SYS_faccessat, 999, "reg", 0));

    {
        struct { long s, n; } ts[2] = { { 100, 5 }, { 200, 7 } };
        R("utimensat(reg)", K(SYS_utimensat, dfd, "reg", ts, 0));
        tshow("stat times after utimensat", "d/reg");
        ts[0].n = ((1l << 30) - 2);                         /* UTIME_OMIT */
        ts[1].s = 300; ts[1].n = 9;
        R("utimensat(OMIT atime)", K(SYS_utimensat, dfd, "reg", ts, 0));
        tshow("stat times after OMIT", "d/reg");
        ts[0].n = 1000000000;
        R("utimensat(bad nsec)", K(SYS_utimensat, dfd, "reg", ts, 0));
        ts[0].n = ts[1].n = ((1l << 30) - 2);
        R("utimensat(both OMIT)", K(SYS_utimensat, dfd, "reg", ts, 0));
        ts[0].s = 400; ts[0].n = 1; ts[1].s = 500; ts[1].n = 2;
        R("utimensat(NULL path = futimens)", K(SYS_utimensat, K(SYS_openat, dfd, "reg", O_RDONLY), 0, ts, 0));
        tshow("stat times after futimens", "d/reg");
        R("utimensat(missing)", K(SYS_utimensat, dfd, "nothing", ts, 0));
        R("utimensat(bad flags)", K(SYS_utimensat, dfd, "reg", ts, 0x4000));
    }

    R("fchdir(dfd)", K(SYS_fchdir, dfd));
    R("getcwd(after fchdir)", K(SYS_getcwd, buf, sizeof buf) > 0 ? 0 : -1);
    NOTE("cwd ends with /d: %s", yn(strlen(buf) > 2 && !strcmp(buf + strlen(buf) - 2, "/d")));
    STAT("stat(reg via cwd)", "reg");
    R("fchdir(file fd)", K(SYS_fchdir, fd));
    R("fchdir(bad fd)", K(SYS_fchdir, 999));
    R("chdir(..)", K(SYS_chdir, ".."));
    long od = K(SYS_openat, dfd, "sub", O_PATH | O_DIRECTORY);
    R("openat(sub O_PATH)", od >= 0 ? 0 : od);
    R("fchdir(O_PATH dir)", K(SYS_fchdir, od));
    R("read(O_PATH fd)", K(SYS_read, od, buf, 1));
    R("write(O_PATH fd)", K(SYS_write, od, buf, 1));
    R("fchmod(O_PATH fd)", K(SYS_fchmod, od, 0700));
    R("ftruncate(O_PATH fd)", K(SYS_ftruncate, od, 0));
    FSTATAT("newfstatat(O_PATH dir, empty)", od, "", AT_EMPTY_PATH);
    R("close(O_PATH dir)", K(SYS_close, od));
    R("rmdir(the cwd)", K(SYS_rmdir, "../sub"));
    { long g = K(SYS_getcwd, buf, sizeof buf); tr("getcwd(deleted)", g > 0 ? 0 : g, NULL); }
    R("chdir(back)", K(SYS_chdir, scratch_));

    R("statx(dfd,reg)", K(SYS_statx, dfd, "reg", 0, 0x7ff, &x));
    NOTE("statx type=%s nlink=%u size=%lu uid=%u gid=%u mode=%04o", ftype(x.mode), x.nlink, (unsigned long)x.size, x.uid, x.gid, x.mode & 07777);
    NOTE("statx mask has basic stats: %s mtime=%ld.%09u", yn((x.mask & 0x7ff) == 0x7ff), (long)x.mts, x.mtn);
    R("statx(empty path)", K(SYS_statx, dfd, "", AT_EMPTY_PATH, 0x7ff, &x));
    NOTE("statx(empty) is dir: %s", yn((x.mode & 0170000) == 040000));
    R("statx(empty no flag)", K(SYS_statx, dfd, "", 0, 0x7ff, &x));
    R("statx(missing)", K(SYS_statx, dfd, "nothing", 0, 0x7ff, &x));
    R("statx(bad flags)", K(SYS_statx, dfd, "reg", 0x40000, 0x7ff, &x));
    R("statx(reserved mask)", K(SYS_statx, dfd, "reg", 0, 0x80000000u, &x));
    R("statx(bad pointer)", K(SYS_statx, dfd, "reg", 0, 0x7ff, 8));
    R("statx(ln nofollow)", K(SYS_statx, dfd, "ln", AT_SYMLINK_NOFOLLOW, 0x7ff, &x));
    NOTE("statx(ln) is link: %s", yn((x.mode & 0170000) == 0120000));
    (void)s;
    return 0;
}
