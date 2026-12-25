/* close_range: what it closes, what it only marks, a table shared through clone(CLONE_FILES), and the errors. */
#include "trace.h"
#include <sched.h>
#include <sys/wait.h>

#define NR_close_range 436
#define UNSHARE 2
#define CLOEXEC 4

static void show(const char *what) {
    char b[64];
    int n = 0;

    for (int fd = 10; fd < 20; fd++) {
        long f = K(SYS_fcntl, fd, F_GETFD);

        b[n++] = f < 0 ? '-' : f ? 'x' : 'o';
    }
    b[n] = 0;
    NOTE("%s: 10..19 %s", what, b);
}

static void fill(void) { for (int fd = 10; fd < 20; fd++) K(SYS_dup3, 0, fd, 0); }

static void child(const char *what, unsigned flags) {
    int st = 0;

    fill();
    long c = K(SYS_clone, CLONE_FILES | SIGCHLD, 0, 0, 0, 0);
    if (c == 0) K(SYS_exit, K(NR_close_range, 12, 14, flags) == 0 && K(SYS_fcntl, 15, F_GETFD) == 0 ? 7 : 1);
    K(SYS_wait4, c, &st, 0, 0);
    NOTE("%s: the child says %d", what, (st >> 8) & 0xff);
    show(what);
}

int main(void) {
    init();
    K(NR_close_range, 3, 9, 0);
    fill();
    R("close_range(12,14)", K(NR_close_range, 12, 14, 0));
    show("closed 12..14");
    R("close_range(12,14) with nothing open", K(NR_close_range, 12, 14, 0));
    long fd = K(SYS_fcntl, 0, F_DUPFD, 10);
    NOTE("the lowest free descriptor from 10 on is %ld", fd);
    fill();
    R("close_range(16,16)", K(NR_close_range, 16, 16, 0));
    show("closed 16");
    fill();
    R("close_range(13,~0,CLOEXEC)", K(NR_close_range, 13, ~0u, CLOEXEC));
    show("marked 13..");
    R("close_range(18,~0)", K(NR_close_range, 18, ~0u, 0));
    show("closed 18..");
    R("close_range(~0,~0)", K(NR_close_range, ~0u, ~0u, 0));
    R("close_range(5000,6000)", K(NR_close_range, 5000, 6000, 0));
    R("close_range(14,13)", K(NR_close_range, 14, 13, 0));
    R("close_range(bad flags)", K(NR_close_range, 12, 13, 1));
    R("close_range(bad flags 8)", K(NR_close_range, 12, 13, 8));
    fill();
    child("shared table", 0);
    child("shared table, UNSHARE", UNSHARE);
    child("shared table, UNSHARE and CLOEXEC", UNSHARE | CLOEXEC);
    /* a pipe's reader sees the end of file only if the write end is really gone */
    int p[2];
    char ch;
    K(SYS_pipe2, p, 0);
    K(SYS_dup3, p[1], 11, 0);
    K(SYS_close, p[1]);
    R("close_range(10,19)", K(NR_close_range, 10, 19, 0));
    R("read(pipe) after its write end went", K(SYS_read, p[0], &ch, 1));
    return 0;
}
