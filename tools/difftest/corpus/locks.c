/* flock(2), POSIX record locks (F_SETLK/F_GETLK), open file description locks, fallocate, sendfile, copy_file_range,
 * and the descriptor table limits. */
#include "trace.h"

#ifndef F_OFD_GETLK
#define F_OFD_GETLK 36
#define F_OFD_SETLK 37
#define F_OFD_SETLKW 38
#endif

struct flk { short type, whence; long start, len; int pid; };

static void lockshow(const char *label, long r, struct flk *l) {
    if (r < 0) tr(label, r, NULL);
    else tr(label, r, "type=%d start=%ld len=%ld pid=%s", l->type, l->start, l->len, l->type == F_UNLCK ? "-" : pidn(l->pid));
}

int main(void) {
    char buf[64];
    struct flk l;

    init();
    scratch("locks");
    long a = K(SYS_open, "f", O_CREAT | O_RDWR, 0644);
    long b = K(SYS_open, "f", O_RDWR);
    R("write(f)", K(SYS_write, a, "0123456789", 10));

    R("flock(a LOCK_EX)", K(SYS_flock, a, 2));
    R("flock(b LOCK_EX|LOCK_NB)", K(SYS_flock, b, 2 | 4));
    R("flock(b LOCK_SH|LOCK_NB)", K(SYS_flock, b, 1 | 4));
    R("flock(a LOCK_SH downgrade)", K(SYS_flock, a, 1));
    R("flock(b LOCK_SH|LOCK_NB)", K(SYS_flock, b, 1 | 4));
    R("flock(a LOCK_EX|LOCK_NB upgrade blocked)", K(SYS_flock, a, 2 | 4));
    R("flock(b LOCK_UN)", K(SYS_flock, b, 8));
    R("flock(a LOCK_EX|LOCK_NB)", K(SYS_flock, a, 2 | 4));
    R("flock(bad op)", K(SYS_flock, a, 0));
    R("flock(bad fd)", K(SYS_flock, 999, 2));
    long c = K(SYS_dup, a);
    R("flock(dup shares the lock)", K(SYS_flock, c, 2 | 4));
    R("close(a keeps lock via dup)", K(SYS_close, a));
    R("flock(b LOCK_EX|LOCK_NB held by dup)", K(SYS_flock, b, 2 | 4));
    R("close(c releases)", K(SYS_close, c));
    R("flock(b LOCK_EX|LOCK_NB)", K(SYS_flock, b, 2 | 4));
    R("flock(b LOCK_UN)", K(SYS_flock, b, 8));

    /* POSIX record locks belong to the process: they never conflict with the same process */
    a = K(SYS_open, "f", O_RDWR);
    l = (struct flk){ F_WRLCK, 0, 0, 5, 0 };
    R("fcntl(F_SETLK WRLCK 0-4)", K(SYS_fcntl, a, F_SETLK, &l));
    l = (struct flk){ F_RDLCK, 0, 2, 2, 0 };
    R("fcntl(F_SETLK RDLCK 2-3 same process)", K(SYS_fcntl, b, F_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, 0, 0, 0 };
    lockshow("fcntl(F_GETLK own lock is invisible)", K(SYS_fcntl, a, F_GETLK, &l), &l);
    l = (struct flk){ F_UNLCK, 0, 0, 0, 0 };
    R("fcntl(F_SETLK UNLCK all)", K(SYS_fcntl, a, F_SETLK, &l));
    l = (struct flk){ 7, 0, 0, 0, 0 };
    R("fcntl(F_SETLK bad type)", K(SYS_fcntl, a, F_SETLK, &l));
    l = (struct flk){ F_WRLCK, 9, 0, 0, 0 };
    R("fcntl(F_SETLK bad whence)", K(SYS_fcntl, a, F_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, -5, 3, 0 };
    R("fcntl(F_SETLK negative start)", K(SYS_fcntl, a, F_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, 0, 0, 0 };
    R("fcntl(F_SETLK on read-only fd)", K(SYS_fcntl, K(SYS_open, "f", O_RDONLY), F_SETLK, &l));
    l = (struct flk){ F_RDLCK, 0, 0, 0, 0 };
    R("fcntl(F_SETLK RDLCK on write-only fd)", K(SYS_fcntl, K(SYS_open, "f", O_WRONLY), F_SETLK, &l));

    /* record locks seen from a child process */
    l = (struct flk){ F_WRLCK, 0, 2, 4, 0 };
    R("fcntl(F_SETLK WRLCK 2-5)", K(SYS_fcntl, a, F_SETLK, &l));
    long pid = K(SYS_fork);
    if (pid == 0) {
        struct flk q = { F_WRLCK, 0, 0, 0, 0 };
        long r = K(SYS_fcntl, a, F_GETLK, &q);
        lockshow("child fcntl(F_GETLK)", r, &q);
        q = (struct flk){ F_WRLCK, 0, 0, 2, 0 };
        R("child fcntl(F_SETLK 0-1 free)", K(SYS_fcntl, a, F_SETLK, &q));
        q = (struct flk){ F_WRLCK, 0, 4, 2, 0 };
        R("child fcntl(F_SETLK 4-5 held)", K(SYS_fcntl, a, F_SETLK, &q));
        q = (struct flk){ F_RDLCK, 0, 4, 2, 0 };
        R("child fcntl(F_SETLK RDLCK 4-5 held)", K(SYS_fcntl, a, F_SETLK, &q));
        q = (struct flk){ F_RDLCK, 0, 8, 1, 0 };
        lockshow("child fcntl(F_GETLK RDLCK vs nothing)", K(SYS_fcntl, a, F_GETLK, &q), &q);
        K(SYS_exit_group, 0);
    }
    K(SYS_wait4, pid, 0, 0, 0);
    l = (struct flk){ F_UNLCK, 0, 0, 0, 0 };
    R("fcntl(F_SETLK UNLCK)", K(SYS_fcntl, a, F_SETLK, &l));

    /* closing any descriptor of the file drops the process's record locks */
    l = (struct flk){ F_WRLCK, 0, 0, 0, 0 };
    R("fcntl(F_SETLK WRLCK whole)", K(SYS_fcntl, a, F_SETLK, &l));
    R("close(b releases POSIX locks)", K(SYS_close, b));
    pid = K(SYS_fork);
    if (pid == 0) {
        struct flk q = { F_WRLCK, 0, 0, 0, 0 };
        lockshow("child fcntl(F_GETLK after sibling close)", K(SYS_fcntl, a, F_GETLK, &q), &q);
        K(SYS_exit_group, 0);
    }
    K(SYS_wait4, pid, 0, 0, 0);

    /* open file description locks conflict between descriptions of one process */
    long o1 = K(SYS_open, "f", O_RDWR), o2 = K(SYS_open, "f", O_RDWR);
    l = (struct flk){ F_WRLCK, 0, 0, 4, 0 };
    R("fcntl(F_OFD_SETLK o1 WRLCK 0-3)", K(SYS_fcntl, o1, F_OFD_SETLK, &l));
    R("fcntl(F_OFD_SETLK o2 WRLCK 0-3)", K(SYS_fcntl, o2, F_OFD_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, 0, 0, 0 };
    lockshow("fcntl(F_OFD_GETLK o2)", K(SYS_fcntl, o2, F_OFD_GETLK, &l), &l);
    l = (struct flk){ F_WRLCK, 0, 0, 4, 5 };
    R("fcntl(F_OFD_SETLK with pid set)", K(SYS_fcntl, o2, F_OFD_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, 4, 4, 0 };
    R("fcntl(F_OFD_SETLK o2 WRLCK 4-7)", K(SYS_fcntl, o2, F_OFD_SETLK, &l));
    l = (struct flk){ F_UNLCK, 0, 0, 0, 0 };
    R("fcntl(F_OFD_SETLK o1 UNLCK)", K(SYS_fcntl, o1, F_OFD_SETLK, &l));
    l = (struct flk){ F_WRLCK, 0, 0, 4, 0 };
    R("fcntl(F_OFD_SETLK o2 WRLCK 0-3 after unlock)", K(SYS_fcntl, o2, F_OFD_SETLK, &l));
    R("close(o1)", K(SYS_close, o1));
    R("close(o2)", K(SYS_close, o2));

    /* fallocate */
    long fa = K(SYS_open, "fa", O_CREAT | O_RDWR | O_TRUNC, 0644);
    R("fallocate(0 0 4096)", K(SYS_fallocate, fa, 0, 0, 4096));
    FSTAT("fstat(after fallocate)", fa);
    R("fallocate(KEEP_SIZE beyond)", K(SYS_fallocate, fa, 1, 4096, 4096));
    FSTAT("fstat(after KEEP_SIZE)", fa);
    R("fallocate(len 0)", K(SYS_fallocate, fa, 0, 0, 0));
    R("fallocate(negative offset)", K(SYS_fallocate, fa, 0, -1, 10));
    R("fallocate(PUNCH_HOLE without KEEP_SIZE)", K(SYS_fallocate, fa, 2, 0, 10));
    R("fallocate(bad fd)", K(SYS_fallocate, 999, 0, 0, 10));
    R("fallocate(read-only fd)", K(SYS_fallocate, K(SYS_open, "fa", O_RDONLY), 0, 0, 10));
    R("fallocate(directory)", K(SYS_fallocate, K(SYS_open, ".", O_RDONLY), 0, 0, 10));
    R("write(fa at 100)", K(SYS_pwrite64, fa, "abcdef", 6, 100));
    R("fallocate(PUNCH_HOLE|KEEP_SIZE)", K(SYS_fallocate, fa, 3, 98, 4));
    R("pread(punched)", K(SYS_pread64, fa, buf, 8, 98));
    NOTE("punched bytes are zero: %s, data kept: %s", yn(buf[0] == 0 && buf[1] == 0 && buf[2] == 0 && buf[3] == 0), yn(buf[4] == 'c' || buf[4] == 'a'));

    /* sendfile and copy_file_range */
    long src = K(SYS_open, "src", O_CREAT | O_RDWR | O_TRUNC, 0644);
    R("write(src)", K(SYS_write, src, "sendfile payload", 16));
    long dst = K(SYS_open, "dst", O_CREAT | O_RDWR | O_TRUNC, 0644);
    long off = 4;
    R("sendfile(with offset)", K(SYS_sendfile, dst, src, &off, 8));
    NOTE("offset after sendfile: %ld", off);
    R("pread(dst)", K(SYS_pread64, dst, buf, 8, 0));
    NOTE("dst holds [%.8s]", buf);
    R("lseek(src SET 0)", K(SYS_lseek, src, 0, 0));
    R("sendfile(no offset)", K(SYS_sendfile, dst, src, 0, 100));
    R("lseek(src CUR)", K(SYS_lseek, src, 0, 1));
    R("sendfile(at EOF)", K(SYS_sendfile, dst, src, 0, 100));
    R("sendfile(bad in fd)", K(SYS_sendfile, dst, 999, 0, 1));
    R("sendfile(bad out fd)", K(SYS_sendfile, 999, src, 0, 1));
    int pp[2];
    K(SYS_pipe, pp);
    R("sendfile(from pipe)", K(SYS_sendfile, dst, pp[0], 0, 1));
    R("sendfile(to pipe)", K(SYS_sendfile, pp[1], src, &(long){ 0 }, 5));
    R("read(pipe)", K(SYS_read, pp[0], buf, 5));
    long cdst = K(SYS_open, "cdst", O_CREAT | O_RDWR | O_TRUNC, 0644);
    long io = 2, oo = 0;
    R("copy_file_range(offsets)", K(SYS_copy_file_range, src, &io, cdst, &oo, 6, 0));
    NOTE("offsets after copy: %ld %ld", io, oo);
    R("pread(cdst)", K(SYS_pread64, cdst, buf, 6, 0));
    NOTE("cdst holds [%.6s]", buf);
    R("copy_file_range(bad flags)", K(SYS_copy_file_range, src, 0, cdst, 0, 1, 1));
    R("copy_file_range(same file overlap)", K(SYS_copy_file_range, src, &(long){ 0 }, src, &(long){ 2 }, 8, 0));
    R("copy_file_range(dir)", K(SYS_copy_file_range, K(SYS_open, ".", O_RDONLY), 0, cdst, 0, 1, 0));
    R("copy_file_range(pipe)", K(SYS_copy_file_range, pp[0], 0, cdst, 0, 1, 0));
    R("copy_file_range(O_APPEND out)", K(SYS_copy_file_range, src, 0, K(SYS_open, "cdst", O_WRONLY | O_APPEND), 0, 1, 0));
    R("copy_file_range(bad fd)", K(SYS_copy_file_range, 999, 0, cdst, 0, 1, 0));

    /* descriptor table limits and dup edge cases */
    long d1 = K(SYS_dup, 0);
    R("dup2(same fd open)", K(SYS_dup2, d1, d1) == d1 ? 0 : -1);
    R("dup2(same fd closed)", K(SYS_dup2, 500, 500));
    R("dup3(same fd)", K(SYS_dup3, d1, d1, 0));
    R("dup3(bad flags)", K(SYS_dup3, d1, d1 + 1, 1));
    R("dup2(negative new)", K(SYS_dup2, d1, -1));
    R("dup2(huge new)", K(SYS_dup2, d1, 1 << 20));
    R("dup(bad fd)", K(SYS_dup, 999));
    R("fcntl(F_DUPFD high)", K(SYS_fcntl, d1, F_DUPFD, 1 << 20));
    long e = K(SYS_fcntl, d1, F_DUPFD, 100);
    R("fcntl(F_DUPFD 100 >= 100)", e >= 100 ? 0 : e);
    R("fcntl(F_DUPFD_CLOEXEC)", K(SYS_fcntl, d1, F_DUPFD_CLOEXEC, 10) >= 10 ? 0 : -1);
    {
        typedef struct { unsigned long cur, max; } rlim_t_;
        rlim_t_ orig, rl;
        R("getrlimit(NOFILE)", K(SYS_getrlimit, 7, &rl));
        NOTE("NOFILE soft=%s hard=%s", yn(rl.cur >= 1024), yn(rl.max >= rl.cur));
        orig = rl;
        rl.cur = 20;
        R("setrlimit(NOFILE 20)", K(SYS_setrlimit, 7, &rl));
        R("dup(d1) near limit", K(SYS_dup, d1) >= 0 ? 0 : -1);
        long n = 0, r;
        while ((r = K(SYS_dup, d1)) >= 0 && n < 100) n++;
        tr("dup until limit", r, NULL);
        NOTE("descriptors made before EMFILE: %s", yn(n > 0 && n < 20));
        R("dup2(new == limit)", K(SYS_dup2, d1, 20));
        R("fcntl(F_DUPFD at limit)", K(SYS_fcntl, d1, F_DUPFD, 20));
        R("open(at limit)", K(SYS_open, "f", O_RDONLY));
        R("setrlimit(NOFILE back)", K(SYS_setrlimit, 7, &orig));
    }
    return 0;
}
