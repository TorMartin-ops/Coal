/* Security: what a process that is not root may do to other processes and to the machine. A child drops to
 * uid/gid 65534 and tries the privileged calls; a root-owned victim process stands in for "somebody else".
 * Every result is compared with Linux: the errno, not just the failure. Calls Coal does not provide at all
 * (chroot, settimeofday, sethostname) are listed in the known divergences. */
#include "trace.h"
#include <sched.h>
#include <sys/wait.h>
#include <netinet/in.h>

static long drop(void) {
    long a = K(SYS_setgid, 65534), b = K(SYS_setuid, 65534);
    return a | b;
}

static void run(const char *label, void (*f)(long), long arg) {
    long c = K(SYS_fork);
    if (c == 0) { f(arg); K(SYS_exit_group, 0); }
    int st = 0;
    K(SYS_wait4, c, &st, 0, 0);
    if (!WIFEXITED(st) || WEXITSTATUS(st)) NOTE("%s: child ended abnormally", label);
}

struct rlim_ { uint64_t cur, max; };
static char *self_path;

static void actor(long victim) {
    long self = K(SYS_getpid);
    struct rlim_ old, lim;

    R("drop", drop());
    R("getuid", K(SYS_getuid));

    R("kill(victim,0)", K(SYS_kill, victim, 0));
    R("kill(victim,SIGTERM)", K(SYS_kill, victim, SIGTERM));
    R("kill(-pgrp(victim),0)", K(SYS_kill, -victim, 0));
    R("kill(-1,0)", K(SYS_kill, -1, 0));
    R("tkill(victim,0)", K(SYS_tkill, victim, 0));
    R("tgkill(victim,victim,0)", K(SYS_tgkill, victim, victim, 0));
    R("kill(self,0)", K(SYS_kill, self, 0));
    R("kill(pid 1,0)", K(SYS_kill, 1, 0));

    R("setpriority(victim,5)", K(SYS_setpriority, 0, victim, 5));
    R("setpriority(self,-5)", K(SYS_setpriority, 0, 0, -5));
    R("setpriority(self,5)", K(SYS_setpriority, 0, 0, 5));
    RF("getpriority(self)", K(SYS_getpriority, 0, 0), "");
    R("setpriority(self,0)", K(SYS_setpriority, 0, 0, 0));
    R("setpriority(self,19)", K(SYS_setpriority, 0, 0, 19));

    R("prlimit(victim,get)", K(SYS_prlimit64, victim, RLIMIT_NOFILE, 0, &old));
    lim = (struct rlim_){ 100, 100 };
    R("prlimit(victim,set)", K(SYS_prlimit64, victim, RLIMIT_NOFILE, &lim, 0));
    R("prlimit(self,get)", K(SYS_prlimit64, 0, RLIMIT_NOFILE, 0, &old));
    R("prlimit(self pid,get)", K(SYS_prlimit64, self, RLIMIT_NOFILE, 0, &old));
    lim = (struct rlim_){ old.cur, old.max };
    lim.max++;
    R("prlimit(self,raise hard)", K(SYS_prlimit64, 0, RLIMIT_NOFILE, &lim, 0));
    lim = (struct rlim_){ 64, old.max };
    R("prlimit(self,lower soft)", K(SYS_prlimit64, 0, RLIMIT_NOFILE, &lim, 0));

    R("setpgid(victim,victim)", K(SYS_setpgid, victim, victim));
    R("setpgid(0,nonexistent group)", K(SYS_setpgid, 0, 30011));
    R("setpgid(0,huge)", K(SYS_setpgid, 0, 999999));
    R("setpgid(0,-1)", K(SYS_setpgid, 0, -1));
    R("setpgid(-1,0)", K(SYS_setpgid, -1, 0));
    R("setpgid(0,0)", K(SYS_setpgid, 0, 0));
    R("setsid(group leader)", K(SYS_setsid));

    long mask = 1;
    R("sched_setaffinity(victim)", K(SYS_sched_setaffinity, victim, 8, &mask));
    R("sched_setaffinity(self)", K(SYS_sched_setaffinity, 0, 8, &mask));
    struct sched_param sp = {0};
    R("sched_setscheduler(victim)", K(SYS_sched_setscheduler, victim, 0, &sp));
    R("sched_setparam(victim)", K(SYS_sched_setparam, victim, &sp));
    R("sched_setscheduler(self,OTHER)", K(SYS_sched_setscheduler, 0, 0, &sp));

    R("reboot(poweroff)", K(SYS_reboot, 0xfee1dead, 672274793, 0x4321fedc));
    R("reboot(bad magic)", K(SYS_reboot, 1, 2, 3));
    R("syslog(clear)", K(SYS_syslog, 5, 0, 0));
    R("syslog(read_clear)", K(SYS_syslog, 4, 0, 0));
    R("syslog(size)", K(SYS_syslog, 10, 0, 0));
    R("syslog(read_all)", K(SYS_syslog, 3, 0, 0));
    R("syslog(bad type)", K(SYS_syslog, 99, 0, 0));

    R("mount(tmpfs)", K(SYS_mount, "none", "/tmp", "tmpfs", 0, ""));
    R("umount2(/tmp)", K(SYS_umount2, "/tmp", 0));
    R("mknod(chr)", K(SYS_mknod, "dt_chr", S_IFCHR | 0600, 0x0103));
    R("mknod(blk)", K(SYS_mknod, "dt_blk", S_IFBLK | 0600, 0x0700));
    R("mknod(fifo)", K(SYS_mknod, "dt_fifo", S_IFIFO | 0600, 0));
    R("mknod(reg)", K(SYS_mknod, "dt_reg", S_IFREG | 0600, 0));
    K(SYS_unlink, "dt_fifo");
    K(SYS_unlink, "dt_reg");

    R("chroot", K(SYS_chroot, "/tmp"));
    struct timeval tv = { 1, 0 };
    R("settimeofday", K(SYS_settimeofday, &tv, 0));
    R("sethostname", K(SYS_sethostname, "dt", 2));

    struct sockaddr_in a = { AF_INET, htons(80), { 0 } };
    long s = K(SYS_socket, AF_INET, SOCK_STREAM, 0);
    R("socket", s >= 0 ? 0 : s);
    R("bind(port 80)", K(SYS_bind, s, &a, sizeof a));
    a.sin_port = htons(1023);
    R("bind(port 1023)", K(SYS_bind, s, &a, sizeof a));
    a.sin_port = htons(8099);
    R("bind(port 8099)", K(SYS_bind, s, &a, sizeof a));
    K(SYS_close, s);
    long u = K(SYS_socket, AF_INET, SOCK_DGRAM, 0);
    a.sin_port = htons(53);
    R("bind(udp port 53)", K(SYS_bind, u, &a, sizeof a));
    K(SYS_close, u);

    R("setuid(0)", K(SYS_setuid, 0));
    R("setgid(0)", K(SYS_setgid, 0));
}

static void leader(long unused) {
    (void)unused;
    long sid = K(SYS_setsid);
    R("setsid(fresh)", sid > 0 ? 0 : sid);
    R("setsid(session leader)", K(SYS_setsid));
    R("setpgid(session leader,0)", K(SYS_setpgid, 0, 0));
}

static void pgrp_rules(long unused) {
    (void)unused;
    int gate[2], ready[2];
    char b = 0;

    K(SYS_pipe, gate);
    K(SYS_pipe, ready);
    long c = K(SYS_fork);
    if (c == 0) {                                        /* waits for the gate, execs, then reports */
        K(SYS_read, gate[0], &b, 1);
        char fd[16];
        snprintf(fd, sizeof fd, "%d", ready[1]);
        char *argv[] = { self_path, "child", fd, 0 };
        long r = K(SYS_execve, self_path, argv, 0);
        K(SYS_exit_group, r == 0 ? 0 : 1);
    }
    R("setpgid(child,child) before exec", K(SYS_setpgid, c, c));
    R("setpgid(child,0)", K(SYS_setpgid, c, 0));
    K(SYS_write, gate[1], &b, 1);
    K(SYS_read, ready[0], &b, 1);
    R("setpgid(child,child) after exec", K(SYS_setpgid, c, c));
    int st = 0;
    K(SYS_kill, c, SIGKILL);
    K(SYS_wait4, c, &st, 0, 0);

    int up[2];
    K(SYS_pipe, up);
    long g = K(SYS_fork);                                /* a group of my own, and the child that joins it */
    if (g == 0) { K(SYS_setpgid, 0, 0); K(SYS_write, up[1], &b, 1); K(SYS_pause); K(SYS_exit_group, 0); }
    K(SYS_read, up[0], &b, 1);
    long h = K(SYS_fork);
    if (h == 0) K(SYS_pause);
    R("setpgid(child,existing group)", K(SYS_setpgid, h, g));
    R("setpgid(child,missing group)", K(SYS_setpgid, h, 777777));
    K(SYS_kill, g, SIGKILL);
    K(SYS_kill, h, SIGKILL);
    K(SYS_wait4, g, &st, 0, 0);
    K(SYS_wait4, h, &st, 0, 0);
}

int main(int argc, char **argv) {
    if (argc == 3) {                                     /* exec'd by pgrp_rules: tell the parent, then wait */
        char b = 1;
        K(SYS_write, atoi(argv[2]), &b, 1);
        for (;;) K(SYS_pause);
    }
    init();
    static char abs_path[256];
    if (argv[0][0] == '/') snprintf(abs_path, sizeof abs_path, "%s", argv[0]);
    else { long n = K(SYS_getcwd, abs_path, sizeof abs_path); (void)n; snprintf(abs_path + strlen(abs_path), sizeof abs_path - strlen(abs_path), "/%s", argv[0]); }
    self_path = abs_path;
    scratch("sec_nonroot");
    K(SYS_chmod, scratch_, 0777);

    int up[2];
    char b = 0;
    K(SYS_pipe, up);
    long victim = K(SYS_fork);
    if (victim == 0) { K(SYS_setpgid, 0, 0); K(SYS_write, up[1], &b, 1); for (;;) K(SYS_pause); }
    K(SYS_read, up[0], &b, 1);
    run("actor", actor, victim);
    run("leader", leader, 0);
    run("pgrp", pgrp_rules, 0);
    int st = 0;
    K(SYS_kill, victim, SIGKILL);
    K(SYS_wait4, victim, &st, 0, 0);
    return 0;
}
