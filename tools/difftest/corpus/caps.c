/* Capability sets and supplementary groups: what they report, how set*id and execve change them, and that they are what decides. */
#include "trace.h"
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/wait.h>

struct hdr { unsigned version; int pid; };
struct data { unsigned eff, perm, inh; };
#define V1 0x19980330u
#define V2 0x20071026u
#define V3 0x20080522u
enum { CHOWN = 0, DAC_OVERRIDE = 1, DAC_READ = 2, FOWNER = 3, KILL = 5, SETGID = 6, SETUID = 7, SETPCAP = 8, BIND = 10, RAW = 13, MKNOD = 27 };
#define BIT(c) (1ull << (c))
#define KEEPCAPS 8
#define AMBIENT 47

static unsigned long long full;         /* what root starts with here (a container may have less than everything) */

static long get(int pid, unsigned long long *e, unsigned long long *p, unsigned long long *i) {
    struct hdr h = { V3, pid };
    struct data d[2] = { { 0 } };
    long r = K(SYS_capget, &h, d);
    *e = (unsigned long long)d[1].eff << 32 | d[0].eff;
    *p = (unsigned long long)d[1].perm << 32 | d[0].perm;
    *i = (unsigned long long)d[1].inh << 32 | d[0].inh;
    return r;
}
static long set(unsigned long long e, unsigned long long p, unsigned long long i) {
    struct hdr h = { V3, 0 };
    struct data d[2] = { { (unsigned)e, (unsigned)p, (unsigned)i }, { (unsigned)(e >> 32), (unsigned)(p >> 32), (unsigned)(i >> 32) } };
    return K(SYS_capset, &h, d);
}
static const char *name(unsigned long long v) {
    static char b[4][24]; static int n;
    if (v == full) return "full";
    char *s = b[n++ & 3];
    snprintf(s, 24, "%llx", v);
    return s;
}
static void show(const char *label) {
    unsigned long long e, p, i;
    long r = get(0, &e, &p, &i);
    tr(label, r, "eff=%s perm=%s inh=%s", name(e), name(p), name(i));
}
static void groups(const char *label) {
    unsigned g[8] = {0};
    long n = K(SYS_getgroups, 8, g);
    tr(label, n, "%u %u %u %u", g[0], g[1], g[2], g[3]);
}
/* fork, run f in the child, wait. */
#define CHILD(...) do { long c_ = K(SYS_fork); if (!c_) { __VA_ARGS__; K(SYS_exit, 0); } int s_; K(SYS_wait4, c_, &s_, 0, 0); } while (0)
static void status_line(const char *key) {
    static char b[4096];
    long f = K(SYS_open, "/proc/self/status", O_RDONLY, 0), n = K(SYS_read, f, b, sizeof b - 1);
    K(SYS_close, f);
    b[n > 0 ? n : 0] = 0;
    char *s = strstr(b, key), *e = s ? strchr(s, '\n') : NULL;
    if (e) *e = 0;
    for (char *q = s; q && *q; q++) if (*q == '\t') *q = ' ';
    NOTE("status %s", s ? s : "has no such line");
}

int main(int argc, char **argv) {
    unsigned long long e, p, i;
    init();
    get(0, &e, &full, &i);
    if (argc > 1) {                                 /* the program an unprivileged or a root task has executed */
        full = strtoull(argv[1], NULL, 16);
        show("capget(after execve)");
        R("prctl(GET_KEEPCAPS, after execve)", K(SYS_prctl, 7, 0, 0, 0, 0));
        unsigned r, ef, s;
        RF("getresuid(after execve)", K(SYS_getresuid, &r, &ef, &s), "%u %u %u", r, ef, s);
        groups("getgroups(after execve)");
        return 0;
    }
    char hex[24];
    snprintf(hex, sizeof hex, "%llx", full);
    /* a copy that uid 1000 can reach whatever directory this program was started from */
    char *self = "/tmp/dt_caps_self", *av[] = { self, hex, 0 };
    static char exe[1 << 20];
    long in = K(SYS_open, "/proc/self/exe", O_RDONLY, 0), len = 0, n;
    tr("open(/proc/self/exe)", in < 0 ? in : 0, NULL);
    while ((n = K(SYS_read, in, exe + len, sizeof exe - len)) > 0) len += n;
    K(SYS_unlink, self);
    long out = K(SYS_open, self, O_CREAT | O_WRONLY, 0755);
    K(SYS_write, out, exe, len);
    K(SYS_close, out); K(SYS_close, in);

    /* the calls themselves */
    show("capget(root)");
    struct hdr h = { V1, 0 };
    struct data d[2];
    memset(d, 0x11, sizeof d);
    RF("capget(version 1)", K(SYS_capget, &h, d), "second half untouched=%s", yn(d[1].eff == 0x11111111));
    h.version = V2;
    R("capget(version 2)", K(SYS_capget, &h, d));
    h.version = 7;
    RF("capget(unknown version)", K(SYS_capget, &h, d), "version now %x", h.version);
    h.version = 0;
    RF("capget(unknown version, no data)", K(SYS_capget, &h, 0), "version now %x", h.version);
    R("capget(bad header)", K(SYS_capget, 8, d));
    R("capget(bad data)", K(SYS_capget, &h, 8));
    h.pid = -1;
    R("capget(negative pid)", K(SYS_capget, &h, d));
    h.pid = 4000000;
    R("capget(no such pid)", K(SYS_capget, &h, d));
    h.pid = (int)K(SYS_getppid);
    h.pid = (int)K(SYS_getpid);
    R("capget(own pid)", K(SYS_capget, &h, d));
    h.version = 7; h.pid = 0;
    R("capset(unknown version)", K(SYS_capset, &h, d));
    R("prctl(CAPBSET_READ, 0)", K(SYS_prctl, 23, 0, 0, 0, 0));
    R("prctl(CAPBSET_READ, 40)", K(SYS_prctl, 23, 40, 0, 0, 0));
    R("prctl(CAPBSET_READ, 41)", K(SYS_prctl, 23, 41, 0, 0, 0));
    R("prctl(CAPBSET_READ, 1000)", K(SYS_prctl, 23, 1000, 0, 0, 0));
    R("prctl(GET_SECUREBITS)", K(SYS_prctl, 27, 0, 0, 0, 0));
    R("prctl(SET_KEEPCAPS, 2)", K(SYS_prctl, KEEPCAPS, 2, 0, 0, 0));

    /* the sets only shrink */
    CHILD(R("capset(drop CHOWN from effective)", set(full & ~BIT(CHOWN), full, 0));
          R("capset(raise it again)", set(full, full, 0));
          R("capset(drop it from permitted)", set(full & ~BIT(CHOWN), full & ~BIT(CHOWN), 0));
          R("capset(raise it again)", set(full, full, 0));
          R("capset(effective beyond permitted)", set(BIT(KILL) | BIT(MKNOD), BIT(KILL), 0));
          R("capset(inheritable)", set(BIT(KILL), BIT(KILL), BIT(KILL)));
          R("capset(inheritable, no SETPCAP)", set(BIT(KILL), BIT(KILL), BIT(KILL) | BIT(MKNOD)));
          show("capget(at the end)"));
    CHILD(R("prctl(CAPBSET_DROP)", K(SYS_prctl, 24, MKNOD, 0, 0, 0));
          R("prctl(CAPBSET_READ, dropped)", K(SYS_prctl, 23, MKNOD, 0, 0, 0));
          show("capget(bounding does not touch the sets)");
          unsigned long long was = full;
          full &= ~BIT(MKNOD);
          snprintf(hex, sizeof hex, "%llx", full); (void)was;
          K(SYS_execve, self, av, 0));

    /* leaving uid 0 */
    CHILD(R("setuid(1000)", K(SYS_setuid, 1000)); show("capget(uid 1000)");
          R("capset(anything)", set(BIT(KILL), BIT(KILL), 0));
          R("prctl(CAPBSET_DROP, uid 1000)", K(SYS_prctl, 24, 0, 0, 0, 0));
          K(SYS_execve, self, av, 0));
    CHILD(R("setresuid(-1, 1000, -1)", K(SYS_setresuid, -1, 1000, -1)); show("capget(euid 1000)");
          R("setresuid(-1, 0, -1)", K(SYS_setresuid, -1, 0, -1)); show("capget(euid 0 again)"));
    CHILD(R("setresuid(1000, 1000, 0)", K(SYS_setresuid, 1000, 1000, 0)); show("capget(saved uid 0)"); K(SYS_execve, self, av, 0));
    CHILD(R("setresuid(0, 1000, 1000)", K(SYS_setresuid, 0, 1000, 1000)); K(SYS_execve, self, av, 0));
    CHILD(R("prctl(SET_KEEPCAPS)", K(SYS_prctl, KEEPCAPS, 1, 0, 0, 0)); K(SYS_setuid, 1000); show("capget(kept)");
          R("prctl(GET_SECUREBITS, kept)", K(SYS_prctl, 27, 0, 0, 0, 0));
          R("chown(kept but not effective)", K(SYS_chown, "/tmp", 0, 0));
          R("capset(raise CHOWN)", set(BIT(CHOWN), full, BIT(CHOWN)));
          R("chown(effective)", K(SYS_chown, "/tmp", 0, 0));
          R("prctl(AMBIENT_RAISE, not inheritable)", K(SYS_prctl, AMBIENT, 2, MKNOD, 0, 0));
          R("prctl(AMBIENT_RAISE)", K(SYS_prctl, AMBIENT, 2, CHOWN, 0, 0));
          R("prctl(AMBIENT_IS_SET)", K(SYS_prctl, AMBIENT, 1, CHOWN, 0, 0));
          R("prctl(AMBIENT_IS_SET, bad)", K(SYS_prctl, AMBIENT, 1, 41, 0, 0));
          R("prctl(AMBIENT, bad argument)", K(SYS_prctl, AMBIENT, 4, 1, 0, 0));
          K(SYS_execve, self, av, 0));

    /* no_new_privs: execve gives nothing back that was given up */
#define NNP() R("prctl(SET_NO_NEW_PRIVS)", K(SYS_prctl, 38, 1, 0, 0, 0))
    CHILD(set(0, 0, 0); K(SYS_execve, self, av, 0));
    CHILD(set(0, 0, 0); NNP(); K(SYS_execve, self, av, 0));
    CHILD(set(full & ~(BIT(CHOWN) | BIT(KILL)), full & ~(BIT(CHOWN) | BIT(KILL)), 0); NNP(); full &= ~(BIT(CHOWN) | BIT(KILL));
          snprintf(hex, sizeof hex, "%llx", full); K(SYS_execve, self, av, 0));
    CHILD(set(0, full, 0); NNP(); K(SYS_execve, self, av, 0));
    CHILD(set(BIT(KILL), BIT(KILL), BIT(KILL)); NNP(); K(SYS_execve, self, av, 0));
    CHILD(NNP(); K(SYS_execve, self, av, 0));

    /* the effective set decides, not the uid */
    scratch("caps");
    K(SYS_close, K(SYS_open, "mine", O_CREAT | O_WRONLY, 0600));
    K(SYS_close, K(SYS_open, "theirs", O_CREAT | O_WRONLY, 0600));
    K(SYS_chown, "theirs", 1000, 1000);
    CHILD(set(0, full, 0);
          RFD("open(own file, no capability)", K(SYS_open, "mine", O_RDWR, 0));
          RFD("open(another's file, no capability)", K(SYS_open, "theirs", O_RDONLY, 0));
          R("access(real root, permitted)", K(SYS_access, "theirs", R_OK | W_OK));
          R("chmod(another's file)", K(SYS_chmod, "theirs", 0644));
          R("chown(own file)", K(SYS_chown, "mine", 1, 1));
          R("mknod(device)", K(SYS_mknod, "dev", 0020600, 0x103));
          R("setgroups", K(SYS_setgroups, 0, 0));
          R("setuid(5)", K(SYS_setuid, 5));
          R("setgid(5)", K(SYS_setgid, 5));
          RFD("socket(raw)", K(SYS_socket, AF_INET, SOCK_RAW, 1));
          struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = 0xe703 };   /* port 999 */
          long s = K(SYS_socket, AF_INET, SOCK_DGRAM, 0);
          R("bind(port 999)", K(SYS_bind, s, &a, sizeof a));
          set(BIT(DAC_READ), full, 0);
          RFD("open(read, DAC_READ_SEARCH)", K(SYS_open, "theirs", O_RDONLY, 0));
          RFD("open(write, DAC_READ_SEARCH)", K(SYS_open, "theirs", O_WRONLY, 0));
          set(BIT(DAC_OVERRIDE), full, 0);
          RFD("open(write, DAC_OVERRIDE)", K(SYS_open, "theirs", O_WRONLY, 0));
          set(BIT(FOWNER), full, 0);
          R("chmod(FOWNER)", K(SYS_chmod, "theirs", 0640)));

    /* supplementary groups */
    unsigned g[] = { 30, 10, 20, 10 };
    groups("getgroups(root)");
    CHILD(R("setgroups(4)", K(SYS_setgroups, 4, g)); groups("getgroups(sorted)"); status_line("Groups:");
          R("getgroups(0)", K(SYS_getgroups, 0, 0));
          R("getgroups(too small)", K(SYS_getgroups, 3, g));
          R("getgroups(negative)", K(SYS_getgroups, -1, g));
          R("getgroups(bad address)", K(SYS_getgroups, 8, 8));
          R("setgroups(65537)", K(SYS_setgroups, 65537, g));
          R("setgroups(bad address)", K(SYS_setgroups, 2, 8));
          g[0] = -1u;
          R("setgroups(group -1)", K(SYS_setgroups, 1, g));
          groups("getgroups(unchanged)");
          K(SYS_chown, "mine", 0, 20); K(SYS_chmod, "mine", 0640);
          K(SYS_chown, "theirs", 0, 21); K(SYS_chmod, "theirs", 0640);
          K(SYS_setresgid, 1000, 1000, 1000); K(SYS_setuid, 1000);
          CHILD(groups("getgroups(in a child)"));
          RFD("open(group 20 may read)", K(SYS_open, "mine", O_RDONLY, 0));
          RFD("open(group 20 may not write)", K(SYS_open, "mine", O_WRONLY, 0));
          RFD("open(group 21)", K(SYS_open, "theirs", O_RDONLY, 0));
          R("access(group 20)", K(SYS_access, "mine", R_OK));
          R("setgroups(uid 1000)", K(SYS_setgroups, 0, 0));
          K(SYS_chdir, "/tmp"); long f = K(SYS_open, "/tmp/dt_caps_own", O_CREAT | O_RDWR, 0600);
          R("fchown(to a group of mine)", K(SYS_fchown, f, -1, 30));
          R("fchown(to another group)", K(SYS_fchown, f, -1, 31));
          R("fchown(another's, no change)", K(SYS_chown, "/tmp", 0, -1));
          K(SYS_unlink, "/tmp/dt_caps_own");
          K(SYS_execve, self, av, 0));
    K(SYS_unlink, self);
    status_line("Groups:");
    status_line("NoNewPrivs:");
    CHILD(set(BIT(KILL), BIT(KILL) | BIT(MKNOD), 0); status_line("CapPrm:"); status_line("CapEff:"); status_line("CapInh:"); status_line("CapAmb:"));
    return 0;
}
