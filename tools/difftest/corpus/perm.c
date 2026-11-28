/* Permission checks on a file system that stores owners and modes (tmpfs): root bypass, search and write bits,
 * sticky directories, ownership changes, setgid directories, umask. */
#include "trace.h"

#define SETID(label, u) R(label, K(SYS_setresuid, u, u, 0) == 0 ? 0 : -1)

static void as_root(void);
static void as_user(long uid, long gid) {
    as_root();
    K(SYS_setresgid, gid, gid, 0);
    K(SYS_setresuid, uid, uid, 0);
}

static void as_root(void) {
    K(SYS_setresuid, 0, 0, 0);
    K(SYS_setresgid, 0, 0, 0);
}

int main(void) {
    char b[16];

    init();
    scratch("perm");
    R("mkdir(shared 0777)", K(SYS_mkdir, "shared", 0777));
    R("chmod(shared 0777)", K(SYS_chmod, "shared", 0777));
    R("mkdir(sticky)", K(SYS_mkdir, "sticky", 0777));
    R("chmod(sticky 1777)", K(SYS_chmod, "sticky", 01777));
    R("mkdir(locked)", K(SYS_mkdir, "locked", 0700));
    RFD("creat(locked/f)", K(SYS_creat, "locked/f", 0644));
    STATM("stat(sticky mode)", "sticky");

    long rf = K(SYS_open, "private", O_CREAT | O_WRONLY, 0600);
    K(SYS_write, rf, "secret", 6);
    K(SYS_close, rf);
    K(SYS_chmod, "private", 0600);
    K(SYS_chown, "shared", 1000, 1000);
    rf = K(SYS_open, "ro", O_CREAT | O_WRONLY, 0444);
    R("write(creat 0444 as root)", K(SYS_write, rf, "x", 1));
    K(SYS_close, rf);

    as_user(1000, 1000);
    RFD("open(private rd as user)", K(SYS_open, "private", O_RDONLY));
    RFD("open(locked/f as user)", K(SYS_open, "locked/f", O_RDONLY));
    R("stat(locked/f as user)", K(SYS_access, "locked/f", 0));
    R("access(private R_OK)", K(SYS_access, "private", 4));
    R("access(ro W_OK)", K(SYS_access, "ro", 2));
    R("access(ro R_OK)", K(SYS_access, "ro", 4));
    RFD("open(ro O_WRONLY)", K(SYS_open, "ro", O_WRONLY));
    RFD("creat(shared/mine)", K(SYS_creat, "shared/mine", 0640));
    STAT("stat(shared/mine owner)", "shared/mine");
    R("mkdir(rootdir)", ({ as_root(); long r_ = K(SYS_mkdir, "rootdir", 0755); as_user(1000, 1000); r_; }));
    RFD("creat(in root-owned dir 0755)", K(SYS_creat, "rootdir/x", 0644));
    R("mkdir(shared/sub)", K(SYS_mkdir, "shared/sub", 0777));
    R("chmod(shared/mine 0600)", K(SYS_chmod, "shared/mine", 0600));
    R("chmod(private as non-owner)", K(SYS_chmod, "private", 0644));
    R("chown(shared/mine to root)", K(SYS_chown, "shared/mine", 0, 0));
    R("chown(shared/mine to self)", K(SYS_chown, "shared/mine", 1000, 1000));
    R("chown(shared/mine group 1001 not member)", K(SYS_chown, "shared/mine", -1, 1001));
    R("utimensat(private NOW non-owner no write)", K(SYS_utimensat, AT_FDCWD, "private", 0, 0));
    R("rename(shared/mine -> shared/yours)", K(SYS_rename, "shared/mine", "shared/yours"));
    R("link(shared/yours -> shared/hl)", K(SYS_link, "shared/yours", "shared/hl"));
    R("unlink(shared/hl)", K(SYS_unlink, "shared/hl"));
    R("rmdir(shared/sub)", K(SYS_rmdir, "shared/sub"));
    R("unlink(locked/f)", K(SYS_unlink, "locked/f"));
    R("unlink(ro in dir without w)", K(SYS_unlink, "ro"));
    R("rename(private -> mine)", K(SYS_rename, "private", "mine"));
    R("truncate(ro)", K(SYS_truncate, "ro", 0));
    as_root();

    /* sticky directory: only the owner of the file or of the directory may remove or rename */
    long k = K(SYS_open, "sticky/rootfile", O_CREAT | O_WRONLY, 0666);
    K(SYS_close, k);
    as_user(1000, 1000);
    RFD("creat(sticky/u1000)", K(SYS_creat, "sticky/u1000", 0666));
    R("unlink(sticky/rootfile as other user)", K(SYS_unlink, "sticky/rootfile"));
    R("rename(sticky/rootfile as other user)", K(SYS_rename, "sticky/rootfile", "sticky/moved"));
    as_user(2000, 2000);
    R("unlink(sticky/u1000 as other user)", K(SYS_unlink, "sticky/u1000"));
    RFD("open(sticky/u1000 rw as other user)", K(SYS_open, "sticky/u1000", O_RDWR));
    as_user(1000, 1000);
    R("unlink(sticky/u1000 as owner)", K(SYS_unlink, "sticky/u1000"));
    as_root();
    R("unlink(sticky/rootfile as root)", K(SYS_unlink, "sticky/rootfile"));

    /* root bypasses read and write bits but not execute on a file nobody can execute */
    RFD("open(private as root)", K(SYS_open, "private", O_RDONLY));
    R("access(private X_OK root, no x bit)", K(SYS_access, "private", 1));
    R("chmod(private 0100)", K(SYS_chmod, "private", 0100));
    R("access(private X_OK root, x bit)", K(SYS_access, "private", 1));
    R("access(ro W_OK as root)", K(SYS_access, "ro", 2));
    RFD("open(locked/f as root)", K(SYS_open, "locked/f", O_RDONLY));

    /* setgid directories pass their group on; setuid and setgid clear on write and chown */
    R("mkdir(sg)", K(SYS_mkdir, "sg", 0777));
    R("chown(sg 0:50)", K(SYS_chown, "sg", 0, 50));
    R("chmod(sg 2777)", K(SYS_chmod, "sg", 02777));
    as_user(1000, 1000);
    RFD("creat(sg/f)", K(SYS_creat, "sg/f", 0644));
    STAT("stat(sg/f inherits group)", "sg/f");
    R("mkdir(sg/d)", K(SYS_mkdir, "sg/d", 0755));
    STATM("stat(sg/d keeps setgid)", "sg/d");
    as_root();
    RFD("creat(suid)", K(SYS_creat, "suid", 0755));
    R("chmod(suid 4755)", K(SYS_chmod, "suid", 04755));
    STATM("stat(suid)", "suid");
    R("write(suid)", ({ long f = K(SYS_open, "suid", O_WRONLY); long r = K(SYS_write, f, "x", 1); K(SYS_close, f); r; }));
    STATM("stat(suid after write)", "suid");
    R("chmod(suid 4755 again)", K(SYS_chmod, "suid", 04755));
    R("chown(suid 5:5)", K(SYS_chown, "suid", 5, 5));
    STATM("stat(suid after chown)", "suid");

    /* umask */
    K(SYS_umask, 077);
    RFD("creat(masked 0666)", K(SYS_creat, "masked", 0666));
    STATM("stat(masked)", "masked");
    R("mkdir(masked dir 0777)", K(SYS_mkdir, "mdir", 0777));
    STATM("stat(masked dir)", "mdir");
    K(SYS_umask, 0);
    RFD("creat(unmasked 0666)", K(SYS_creat, "unmasked", 0666));
    STATM("stat(unmasked)", "unmasked");
    R("umask(022 returns old)", K(SYS_umask, 022));
    R("umask(high bits)", K(SYS_umask, 0170777));
    R("umask(restore)", K(SYS_umask, 022));
    (void)b;
    return 0;
}
