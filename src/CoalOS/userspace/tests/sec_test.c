/* Regression tests for the kernel's trust boundaries: what an untrusted program can do with its descriptors, its
 * signal frames, its control messages and its credentials. Each test names the failure it guards against; they run
 * on the release kernel and, under the sanitizers, on the debug kernel. `sec_test NAME` runs one test. */

#include <libc/stdio.h>
#include <libc/string.h>
#include <libc/stdlib.h>
#include <libc/unistd.h>
#include <libc/fcntl.h>
#include <libc/errno.h>
#include <libc/signal.h>
#include <libc/syscall.h>
#include <libc/time.h>
#include <libc/sys/wait.h>
#include <libc/sys/socket.h>
#include <libc/stdbool.h>
#include "check.h"

#define SA_RESTORER 0x04000000ul
#define RLIMIT_NOFILE_N 7

struct k_iov { void *base; unsigned long len; };
struct k_msghdr { void *name; unsigned namelen; struct k_iov *iov; unsigned long iovlen; void *control; unsigned long controllen; int flags; };
struct k_cmsg { unsigned long len; int level, type; };
struct k_rlim { unsigned long cur, max; };

static void msleep(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000 };
    nanosleep(&ts, NULL);
}

/* Runs fn in a child; reports its exit status, or -1 when it does not finish within ms (a stuck kernel loop). */
static int run_child(void (*fn)(void), long ms) {
    pid_t kid = fork();
    int st = 0;

    if (kid == 0) { fn(); _exit(0); }
    for (long waited = 0; waited <= ms; waited += 5) {
        if (waitpid(kid, &st, WNOHANG) == kid) return WIFEXITED(st) ? WEXITSTATUS(st) : 128 + (WTERMSIG(st));
        msleep(5);
    }
    kill(kid, SIGKILL);
    return -1;
}

static int unix_listener(const char *name, int backlog) {
    struct { unsigned short fam; char path[30]; } a = { AF_UNIX, { 0 } };
    size_t n = strlen(name);
    int fd = (int)__sc(SYS_SOCKET, AF_UNIX, SOCK_STREAM, 0, 0, 0);

    memcpy(a.path + 1, name, n);
    if (fd < 0 || __sc(SYS_BIND, fd, (long)&a, 2 + 1 + n, 0, 0) != 0 || __sc(SYS_LISTEN, fd, backlog, 0, 0, 0) != 0) return -1;
    return fd;
}

static int unix_client(const char *name) {
    struct { unsigned short fam; char path[30]; } a = { AF_UNIX, { 0 } };
    size_t n = strlen(name);
    int fd = (int)__sc(SYS_SOCKET, AF_UNIX, SOCK_STREAM, 0, 0, 0);

    memcpy(a.path + 1, name, n);
    if (fd < 0 || __sc(SYS_CONNECT, fd, (long)&a, 2 + 1 + n, 0, 0) != 0) return -1;
    return fd;
}

/* The next free descriptor number, used to put RLIMIT_NOFILE exactly there. */
static int next_free_fd(void) {
    int fd = dup(0);

    close(fd);
    return fd;
}

static void set_nofile(unsigned long cur) {
    struct k_rlim r;

    __sc(SYS_GETRLIMIT, RLIMIT_NOFILE_N, (long)&r, 0, 0, 0);
    r.cur = cur;
    __sc(SYS_SETRLIMIT, RLIMIT_NOFILE_N, (long)&r, 0, 0, 0);
}

//============================================================================
// C1: accept() and socketpair() when the descriptor table is full
//============================================================================

static void test_accept_emfile(void) {
    int l = unix_listener("sec-acc", 4);
    struct k_rlim saved;

    CHECK(l >= 0);
    __sc(SYS_GETRLIMIT, RLIMIT_NOFILE_N, (long)&saved, 0, 0, 0);
    for (int round = 0; round < 200; round++) {
        int c = unix_client("sec-acc"), n = next_free_fd();
        char b = 0;

        CHECK(c >= 0);
        set_nofile((unsigned long)n);
        CHECK(__sc(SYS_ACCEPT4, l, 0, 0, SOCK_NONBLOCK, 0) == -EMFILE);
        set_nofile(saved.cur);
        CHECK(__sc(SYS_SENDTO, c, (long)"x", 1, 0, 0) == 1);                  /* the client must still be connected ... */
        int s = (int)__sc(SYS_ACCEPT4, l, 0, 0, 0, 0);                         /* ... and its connection still queued */
        CHECK(s >= 0);
        CHECK(s >= 0 && read(s, &b, 1) == 1 && b == 'x');
        if (s >= 0) close(s);
        close(c);
    }
    close(l);
}

static void test_socketpair_emfile(void) {
    struct k_rlim saved;
    int sv[2] = { -1, -1 };

    __sc(SYS_GETRLIMIT, RLIMIT_NOFILE_N, (long)&saved, 0, 0, 0);
    for (int round = 0; round < 200; round++) {
        int n = next_free_fd();

        set_nofile((unsigned long)n);
        CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) == -EMFILE);
        set_nofile((unsigned long)n + 1);                       /* room for one descriptor only */
        CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) == -EMFILE);
        CHECK(next_free_fd() == n);                              /* nothing was left installed */
        set_nofile(saved.cur);
    }
    CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) == 0);
    CHECK(write(sv[0], "y", 1) == 1);
    close(sv[0]);
    close(sv[1]);
}

//============================================================================
// H4: control message lengths that wrap
//============================================================================

static long send_ctl(int fd, const void *ctl, unsigned long clen) {
    char byte = 'x';
    struct k_iov iov = { &byte, 1 };
    struct k_msghdr m = { 0, 0, &iov, 1, (void *)ctl, clen, 0 };

    return __sc(SYS_SENDMSG, fd, (long)&m, MSG_DONTWAIT, 0, 0);
}

struct cred_cmsg { struct k_cmsg h; int pid, uid, gid; int pad; };

static int cmsg_probe(int which) {
    int sv[2];
    struct cred_cmsg ok = { { 28, SOL_SOCKET, 2 }, 0, 0, 0, 0 };
    union { struct cred_cmsg c[2]; char raw[128]; } u;
    long r;

    if (__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) != 0) return -100;
    ok.pid = getpid(); ok.uid = getuid(); ok.gid = (int)__sc(SYS_GETGID, 0, 0, 0, 0, 0);
    memset(&u, 0, sizeof u);
    u.c[0] = ok;
    u.c[1] = ok;
    switch (which) {
    case 0: u.c[0].h.len = 0xFFFFFFFFFFFFFFF8ul; break;                /* the audit's first header */
    case 1: u.c[0].h.len = 0; break;
    case 2: u.c[0].h.len = 1; break;
    case 3: u.c[1].h.len = 0xFFFFFFFFFFFFFFE0ul; break;                /* offset 32 + length wraps to 0 */
    case 4: u.c[1].h.len = 0xFFFFFFFFFFFFFFFFul; break;
    case 5: u.c[0].h.len = 0x8000000000000020ul; break;
    }
    r = send_ctl(sv[0], &u, 64);
    close(sv[0]);
    close(sv[1]);
    return (int)r;
}

static void cmsg_child(void) {
    for (int i = 0; i < 6; i++) if (cmsg_probe(i) != -EINVAL) _exit(10 + i);
}

static void test_cmsg_wrap(void) {
    CHECK(run_child(cmsg_child, 3000) == 0);
    CHECK(cmsg_probe(-1) == 1);                                        /* two well-formed headers still go through */
}

//============================================================================
// H5: a chain of sockets, each in flight on the next, released by one close
//============================================================================

static void test_scm_chain(void) {
    enum { N = 4000 };
    int cur = -1, sv[2], base = next_free_fd();

    CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) == 0);
    close(sv[0]);
    cur = sv[1];
    for (int i = 1; i < N; i++) {
        struct { struct k_cmsg h; int fd, pad; } cm = { { 20, SOL_SOCKET, 1 }, cur, 0 };

        if (__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) != 0) { CHECK(0); return; }
        if (send_ctl(sv[0], &cm, sizeof cm) != 1) { CHECK(0); return; }
        close(cur);
        close(sv[0]);
        cur = sv[1];
    }
    close(cur);                                                        /* the whole chain unwinds from here */
    CHECK(next_free_fd() == base);
}

/* A listener whose descriptor rides in the queue of a connection still waiting in its own accept queue: only that
 * queue keeps it, so the pair is a cycle the collector frees (the name becomes free); while another descriptor of the
 * listener is open nothing is freed, and accepting the connection hands the listener back. */
static void test_scm_listener_cycle(void) {
    for (int keep = 0; keep < 2; keep++) {
        int l = unix_listener("scm-lcycle", 4), c = unix_client("scm-lcycle"), d = keep ? dup(l) : -1, again;
        struct { struct k_cmsg h; int fd, pad; } cm = { { 20, SOL_SOCKET, 1 }, l, 0 };

        CHECK(l >= 0 && c >= 0 && (!keep || d >= 0));
        CHECK(send_ctl(c, &cm, sizeof cm) == 1);               /* into the queue of the connection not yet accepted */
        close(l);
        close(c);
        again = unix_listener("scm-lcycle", 4);
        CHECK(keep ? again < 0 : again >= 0);                   /* freed only when nothing else held the listener */
        if (again >= 0) close(again);
        if (!keep) continue;
        {
            int a = (int)__sc(SYS_ACCEPT4, d, 0, 0, 0, 0), got = -1;
            union { struct { struct k_cmsg h; int fd, pad; } c; char raw[64]; } u;
            char byte;
            struct k_iov iov = { &byte, 1 };
            struct k_msghdr m = { 0, 0, &iov, 1, &u, sizeof u, 0 };

            memset(&u, 0, sizeof u);
            CHECK(a >= 0 && __sc(SYS_RECVMSG, a, (long)&m, 0, 0, 0) == 1 && u.c.h.type == 1);
            got = u.c.fd;
            CHECK(got >= 0);
            close(a);
            close(d);
            again = unix_listener("scm-lcycle", 4);
            CHECK(again < 0);                                   /* the received descriptor still holds it */
            close(got);
            again = unix_listener("scm-lcycle", 4);
            CHECK(again >= 0);
            if (again >= 0) close(again);
        }
    }
}

//============================================================================
// H1, H2: rt_sigreturn with a frame the program forged
//============================================================================

struct k_sigctx { unsigned long r[18]; unsigned short cs, gs, fs, ss; unsigned long err, trapno, oldmask, cr2, fpstate, reserved[8]; };
struct k_ucontext { unsigned long flags, link; struct { unsigned long sp; int flags, pad; unsigned long size; } stack; struct k_sigctx sc; unsigned long mask; };
enum { R_RSP = 15, R_RIP = 16, R_EFLAGS = 17 };
struct k_sigaction { void (*handler)(int, void *, void *); unsigned long flags, restorer, mask; };
extern void __sigreturn(void);

static int g_forge;
static volatile unsigned long g_flags_after;
static volatile int g_survived, g_reserved_nonzero;

/* Runs as the SIGUSR1 handler: rewrites the frame it will return through. */
static void forge(int sig, void *info, void *uctx) {
    struct k_ucontext *uc = uctx;
    unsigned char *fx = (unsigned char *)uc->sc.fpstate;

    (void)sig; (void)info;
    switch (g_forge) {
    case 0: *(unsigned *)(fx + 24) = 0xFFFFFFFFu; break;                                   /* MXCSR reserved bits */
    case 1: *(unsigned *)(fx + 24) = 0x00010000u; break;                                   /* one reserved bit */
    case 2: uc->sc.r[R_RIP] = 0x8000000000000000ul; break;                                 /* non-canonical rip */
    case 3: uc->sc.r[R_RIP] = 0xffffffff81000000ul; break;                                 /* a kernel address */
    case 4: uc->sc.r[R_RSP] = 0x8000000000000000ul; break;                                 /* non-canonical rsp */
    case 5: uc->sc.cs = 0x08; uc->sc.ss = 0x10; uc->sc.gs = uc->sc.fs = 0x08; break;      /* kernel selectors: ignored */
    case 6: uc->sc.r[R_EFLAGS] |= 0x3000 | 0x4000 | 0x20000 | 0x10000 | 0x80000 | 0x100000; break;   /* IOPL NT VM RF VIF VIP */
    case 7: uc->sc.fpstate = 0x1000; break;                                                /* an unmapped FPU image */
    case 8: uc->sc.r[R_RIP] = 0x00007ffffffff000ul; break;                                 /* the first address past user space */
    case 9: uc->sc.r[R_RSP] = 0xffff800000000000ul; break;                                 /* canonical, but kernel half */
    case 10: uc->sc.fpstate = 0; break;                                                    /* no FPU image: allowed */
    case 11:                                                                               /* what the kernel left unwritten in the image */
        for (int i = 416; i < 512; i++) if (fx[i]) g_reserved_nonzero = 1;
        break;
    }
}

/* Returns the wait status of a child that raises SIGUSR1 with forge case n active, 0x100 when it ran on to the end. */
static int forged_return(int n) {
    pid_t kid = fork();
    int st = 0;

    if (kid == 0) {
        struct k_sigaction sa = { forge, 0x04000000ul | 4 /* SA_RESTORER | SA_SIGINFO */, (unsigned long)__sigreturn, 0 };
        unsigned long flags;

        __sc(SYS_RT_SIGACTION, SIGUSR1, (long)&sa, 0, 8, 0);
        g_forge = n;
        __asm__ volatile("fld1\n\tfstp %%st(0)" ::: "memory");                            /* the process owns FPU state */
        kill(getpid(), SIGUSR1);
        __asm__ volatile("pushfq\n\tpopq %0" : "=r"(flags));
        g_flags_after = flags;
        if (n == 6 && (flags & (0x3000 | 0x4000 | 0x20000))) _exit(3);                       /* IOPL, NT or VM leaked */
        _exit(n == 11 && g_reserved_nonzero ? 4 : 0);
    }
    if (waitpid(kid, &st, 0) != kid) return -1;
    return st;
}

static bool segv(int st) { return WIFSIGNALED(st) && WTERMSIG(st) == SIGSEGV; }
static bool clean(int st) { return WIFEXITED(st) && WEXITSTATUS(st) == 0; }

static void test_sigreturn_forged(void) {
    CHECK(segv(forged_return(0)));                  /* MXCSR with reserved bits: fxrstor would fault in the kernel */
    CHECK(segv(forged_return(1)));
    CHECK(segv(forged_return(2)));                  /* iretq to a non-canonical rip would fault with the user's GS loaded */
    CHECK(segv(forged_return(3)));
    CHECK(segv(forged_return(4)));
    CHECK(clean(forged_return(5)));                 /* selectors in the frame are not used */
    CHECK(clean(forged_return(6)));                 /* IOPL, NT, VM do not survive */
    CHECK(segv(forged_return(7)));
    CHECK(segv(forged_return(8)));
    CHECK(segv(forged_return(9)));
    CHECK(clean(forged_return(10)));
    CHECK(clean(forged_return(11)));                /* bytes FXSAVE does not write are zero, not stale kernel heap */
    CHECK(clean(forged_return(5)));                 /* and the kernel is still running */
}

static void test_clone_bases(void) {
    long r;
    int st = 0;

    /* a non-canonical TLS base would fault when the kernel loads it */
    CHECK(__sc(SYS_CLONE, 0x80000 | SIGCHLD /* CLONE_SETTLS */, 0, 0, 0, 0x8000000000000000ul) == -EPERM);
    CHECK(__sc(SYS_CLONE, 0x80000 | SIGCHLD, 0, 0, 0, 0xffff800000000000ul) == -EPERM);
    CHECK(__sc(SYS_ARCH_PRCTL, 0x1002, 0x8000000000000000ul, 0, 0, 0) == -EPERM);
    CHECK(__sc(SYS_ARCH_PRCTL, 0x1001, 0xffff800000000000ul, 0, 0, 0) == -EPERM);
    CHECK(__sc(SYS_ARCH_PRCTL, 0x1001, 0x00007ffffffff000ul, 0, 0, 0) == -EPERM);

    /* a child that starts with a stack pointer the CPU refuses never gets to run user code: iretq faults, and the
     * kernel turns that into a signal for the child (hardware that does not check rsp lets it exit cleanly) */
    __asm__ volatile("syscall\n\t"
                     "test %%rax, %%rax\n\t"
                     "jnz 1f\n\t"
                     "mov $60, %%eax\n\t"
                     "xor %%edi, %%edi\n\t"
                     "syscall\n"
                     "1:"
                     : "=a"(r) : "0"((long)SYS_CLONE), "D"((long)SIGCHLD), "S"(0x8000000000000000ul), "d"(0L) : "rcx", "r11", "memory");
    CHECK(r > 0);
    CHECK(waitpid((pid_t)r, &st, 0) == (pid_t)r);
    CHECK(clean(st) || segv(st) || (WIFSIGNALED(st) && WTERMSIG(st) == 7));
}

//============================================================================
// H3: the user's GS base is never read through a swapgs window
//============================================================================

/* Sets and reads back both user bases, `iters` times. A task switch landing between the kernel's read of the CPU's bases
 * and its write back used to store the old value over the new one, so this runs in several processes at once: every
 * process is preempted for the others. Returns 0 when every read-back matched. */
static int gsbase_loop(unsigned long iters, unsigned long salt) {
    static unsigned long buf[4096];

    for (unsigned long i = 0; i < iters; i++) {
        unsigned long want_gs = (unsigned long)&buf[(i + salt) & 1023];
        unsigned long want_fs = (unsigned long)&buf[2048 + ((i * 7 + salt) & 1023)];
        unsigned long got_gs = 0, got_fs = 0;
        long r1 = __sc(SYS_ARCH_PRCTL, i & 1 ? 0x1001 : 0x1002, i & 1 ? want_gs : want_fs, 0, 0, 0);
        long r2 = __sc(SYS_ARCH_PRCTL, i & 1 ? 0x1002 : 0x1001, i & 1 ? want_fs : want_gs, 0, 0, 0);
        long r3 = __sc(SYS_ARCH_PRCTL, 0x1004, (long)&got_gs, 0, 0, 0);
        long r4 = __sc(SYS_ARCH_PRCTL, 0x1003, (long)&got_fs, 0, 0, 0);

        if (r1 || r2 || r3 || r4 || got_gs != want_gs || got_fs != want_fs) {
            printf("sec_test: gsbase_race: iteration %lu rc=%ld/%ld/%ld/%ld gs want=%#lx got=%#lx fs want=%#lx got=%#lx\n",
                   i, r1, r2, r3, r4, want_gs, got_gs, want_fs, got_fs);
            return 1;
        }
    }
    __sc(SYS_ARCH_PRCTL, 0x1001, 0, 0, 0, 0);
    __sc(SYS_ARCH_PRCTL, 0x1002, 0, 0, 0, 0);
    return 0;
}

static void test_gsbase_race(void) {
    pid_t kid[2];
    int st, bad = 0;

    /* thousands of timer ticks land between these calls; a tick inside a swapgs window ran the kernel on this base */
    for (int k = 0; k < 2; k++) {
        kid[k] = fork();
        if (kid[k] == 0) _exit(gsbase_loop(60000, 100 * (k + 1)));
    }
    bad |= gsbase_loop(60000, 0);
    for (int k = 0; k < 2; k++)
        if (kid[k] < 0 || waitpid(kid[k], &st, 0) != kid[k] || !WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
    CHECK(!bad);
}

/* A child starts with the parent's bases as they are in the CPU: user code with FSGSBASE changes them without
 * telling the kernel, so a copy of the process record alone (as old as the last task switch) is stale. */
static bool have_fsgsbase(void) {
    unsigned eax = 7, ebx, ecx = 0, edx;

    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return ebx & 1;                                 /* the kernel turns CR4.FSGSBASE on whenever the CPU has it */
}

static void test_clone_live_bases(void) {
    static unsigned long buf[64];
    unsigned long want = (unsigned long)&buf[5];
    pid_t kid;
    int st = 0;

    if (!have_fsgsbase()) return;
    __sc(SYS_ARCH_PRCTL, 0x1001, (unsigned long)&buf[1], 0, 0, 0);     /* the kernel's record says buf[1] ... */
    __asm__ volatile("wrgsbase %0" : : "r"(want));                      /* ... the CPU says buf[5] */
    kid = fork();
    if (kid == 0) {
        unsigned long got;

        __asm__ volatile("rdgsbase %0" : "=r"(got));
        _exit(got == want ? 0 : 1);
    }
    CHECK(kid > 0 && waitpid(kid, &st, 0) == kid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    __asm__ volatile("wrgsbase %0" : : "r"(0ul));
    __sc(SYS_ARCH_PRCTL, 0x1001, 0, 0, 0, 0);
}

static volatile int g_fpu_sig;

static void fpu_handler(int sig, void *info, void *uctx) {
    struct k_ucontext *uc = uctx;
    unsigned char *fx = (unsigned char *)uc->sc.fpstate;

    (void)sig; (void)info;
    if (fx) { memset(fx + 160 + 16, 0x5a, 16); g_fpu_sig = 1; }      /* xmm1 of the interrupted code becomes the pattern */
}

/* A signal return restoring the FPU state while other processes run: a task switch between the copy into the save area
 * and the load of the registers let the next task's device-not-available store the live registers over the copy. */
static int fpu_loop(int iters) {
    struct k_sigaction sa = { fpu_handler, 0x04000000ul | 4, (unsigned long)__sigreturn, 0 };

    __sc(SYS_RT_SIGACTION, SIGUSR1, (long)&sa, 0, 8, 0);
    for (int i = 0; i < iters; i++) {
        unsigned char out[16];
        static const unsigned char zero[16];

        g_fpu_sig = 0;
        __asm__ volatile("movdqu %0, %%xmm1" : : "m"(zero) : "xmm1");
        kill(getpid(), SIGUSR1);
        __asm__ volatile("movdqu %%xmm1, %0" : "=m"(out));
        if (!g_fpu_sig) return 2;
        for (int k = 0; k < 16; k++)
            if (out[k] != 0x5a) { printf("sec_test: fpu_sigreturn: iteration %d xmm1[%d]=%#x\n", i, k, out[k]); return 1; }
    }
    return 0;
}

static void test_fpu_sigreturn_race(void) {
    pid_t kid[2];
    int st, bad = 0;

    for (int k = 0; k < 2; k++) {
        kid[k] = fork();
        if (kid[k] == 0) _exit(fpu_loop(20000));
    }
    bad |= fpu_loop(20000);
    for (int k = 0; k < 2; k++)
        if (kid[k] < 0 || waitpid(kid[k], &st, 0) != kid[k] || !WIFEXITED(st) || WEXITSTATUS(st)) bad = 1;
    CHECK(!bad);
}

//============================================================================
// H6: a virtio device that lies (debug kernel only: the fake device lives in kernel/debug)
//============================================================================

static void test_virtio_liar(void) {
    long r = __sc(0x1000, 100, 0, 0, 0, 0);

    if (r == -ENOSYS) { printf("sec_test: virtio_liar skipped (release kernel)\n"); return; }
    if (r) printf("sec_test: virtio_selftest failed at line %ld\n", r);
    CHECK(r == 0);
}

/* The stall dump the test kit asks for with an NMI must finish whatever the CPUs were doing: an NMI to this CPU while it
 * holds the log lock or the screen's lock, and to another CPU while this one holds the log lock (debug kernel only). */
static void test_nmi_in_log(void) {
    for (long which = 0; which < 3; which++) {
        long r = __sc(0x1000, 101, which, 0, 0, 0);

        if (r == -ENOSYS) { printf("sec_test: nmi_in_log skipped (release kernel)\n"); return; }
        if (r == 2) { printf("sec_test: nmi_in_log %ld skipped (one CPU)\n", which); continue; }
        if (r) printf("sec_test: nmi_in_log %ld: %ld\n", which, r);
        CHECK(r == 0);
    }
}

//============================================================================
// M2: a failed vsock connect must give its receive ring back
//============================================================================

static unsigned long free_ram(void) {
    unsigned long si[16] = { 0 };
    __sc(SYS_SYSINFO, (long)si, 0, 0, 0, 0);
    return si[5];                                               /* freeram follows uptime, loads[3] and totalram */
}

static void test_vsock_connect_leak(void) {
    struct { unsigned short fam, pad; unsigned port, cid; unsigned char zero[4]; } a = { 40, 0, 4999, 2, { 0 } };
    int fd = (int)__sc(SYS_SOCKET, 40, SOCK_STREAM, 0, 0, 0);

    if (fd < 0) { printf("sec_test: vsock_connect_leak skipped (no vsock device)\n"); return; }
    unsigned long before = free_ram();
    for (int i = 0; i < 40; i++) __sc(SYS_CONNECT, fd, (long)&a, sizeof a, 0, 0);       /* nobody listens: refused */
    unsigned long used = before - free_ram();
    CHECK(used < 40ul * 65536 / 4);                             /* 40 leaked 64 KiB rings would be 2.5 MiB */
    close(fd);
}

//============================================================================
// M4, M6, M10, M11: accounting, padding, and arithmetic on user-supplied numbers
//============================================================================

static void test_unix_empty_messages(void) {
    int sv[2], pv[2];
    char c;

    CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, SOCK_STREAM, 0, (long)sv, 0) == 0);
    CHECK(__sc(SYS_SENDTO, sv[0], (long)&c, 0, 0, 0) == 0);               /* queues nothing: not an end of file */
    CHECK(__sc(SYS_RECVFROM, sv[1], (long)&c, 1, 0x40 /* MSG_DONTWAIT */, 0) == -EAGAIN);
    CHECK(__sc(SYS_SENDTO, sv[0], (long)"x", 1, 0, 0) == 1);
    CHECK(__sc(SYS_RECVFROM, sv[1], (long)&c, 1, 0, 0) == 1 && c == 'x');

    CHECK(__sc(SYS_SOCKETPAIR, AF_UNIX, 5 /* SOCK_SEQPACKET */, 0, (long)pv, 0) == 0);
    int queued = 0;
    for (int i = 0; i < 100000; i++) {                                    /* the queue must fill: no unbounded growth */
        long r = __sc(SYS_SENDTO, pv[0], (long)&c, 0, 0x40, 0);
        if (r == -EAGAIN) break;
        CHECK(r == 0);
        queued++;
    }
    CHECK(queued > 0 && queued < 100000);
    for (int i = 0; i < queued; i++) CHECK(__sc(SYS_RECVFROM, pv[1], (long)&c, 1, 0x40, 0) == 0);
    CHECK(__sc(SYS_RECVFROM, pv[1], (long)&c, 1, 0x40, 0) == -EAGAIN);    /* drained: the counters are back at zero */
    CHECK(__sc(SYS_SENDTO, pv[0], (long)&c, 0, 0x40, 0) == 0);            /* and the sender can queue again */
    close(sv[0]); close(sv[1]); close(pv[0]); close(pv[1]);
}

static void test_getdents_padding(void) {
    static unsigned char buf[4096];
    int fd = (int)__sc(SYS_OPEN, (long)"/", 0, 0, 0, 0);
    long n;

    CHECK(fd >= 0);
    memset(buf, 0xAA, sizeof buf);
    n = __sc(SYS_GETDENTS64, fd, (long)buf, sizeof buf, 0, 0);
    CHECK(n > 0);
    for (long off = 0; off < n;) {
        unsigned short reclen = *(unsigned short *)(buf + off + 16);
        const char *name = (const char *)buf + off + 19;
        long used = 19 + (long)strlen(name) + 1;

        CHECK(reclen >= used && off + reclen <= n);
        for (long i = used; i < reclen; i++) CHECK(buf[off + i] == 0);    /* padding must not leak stale bytes */
        off += reclen;
    }
    close(fd);
}

static void test_wait_nanosleep_edges(void) {
    struct { long sec, nsec; } far = { 0x7fffffffffffffffL, 999999999 }, bad = { 1, 1000000000L };

    CHECK(__sc(SYS_WAIT4, -2147483647 - 1, 0, 1 /* WNOHANG */, 0, 0) == -ESRCH);
    CHECK(__sc(SYS_CLOCK_NANOSLEEP, 1, 0, (long)&bad, 0, 0) == -EINVAL);
    far.sec = 1;                                                           /* absolute deadline in the past: returns */
    CHECK(__sc(SYS_CLOCK_NANOSLEEP, 1, 1, (long)&far, 0, 0) == 0);
    far.sec = 0x7fffffffffffffffL;                                         /* absolute deadline that wraps: must not return at once */
    pid_t kid = fork();
    if (kid == 0) { __sc(SYS_CLOCK_NANOSLEEP, 1, 1, (long)&far, 0, 0); _exit(7); }
    msleep(100);
    CHECK(waitpid(kid, NULL, WNOHANG) == 0);                               /* still asleep */
    kill(kid, SIGKILL);
    waitpid(kid, NULL, 0);
}

//============================================================================
// M7: the BSS of an executable is demand zero and counts against RLIMIT_AS
//============================================================================

static void write_big_bss_elf(const char *path) {
    unsigned char img[192];
    unsigned long phoff = 64, base = 0x10000000ul, memsz = 512ul << 20;
    static const unsigned char code[] = { 0xb8, 0x3c, 0, 0, 0, 0xbf, 42, 0, 0, 0, 0x0f, 0x05 };   /* exit(42) */

    memset(img, 0, sizeof img);
    memcpy(img, "\177ELF\2\1\1", 7);
    *(unsigned short *)(img + 16) = 2;                          /* ET_EXEC */
    *(unsigned short *)(img + 18) = 62;                         /* EM_X86_64 */
    *(unsigned *)(img + 20) = 1;
    *(unsigned long *)(img + 24) = base + 120;                  /* entry */
    *(unsigned long *)(img + 32) = phoff;
    *(unsigned short *)(img + 52) = 64;
    *(unsigned short *)(img + 54) = 56;
    *(unsigned short *)(img + 56) = 1;
    *(unsigned *)(img + 64) = 1;                                /* PT_LOAD */
    *(unsigned *)(img + 68) = 7;                                /* RWX */
    *(unsigned long *)(img + 80) = base;                        /* p_vaddr */
    *(unsigned long *)(img + 88) = base;
    *(unsigned long *)(img + 96) = 120 + sizeof code;           /* p_filesz */
    *(unsigned long *)(img + 104) = memsz;                      /* p_memsz */
    *(unsigned long *)(img + 112) = 4096;
    memcpy(img + 120, code, sizeof code);
    int fd = (int)__sc(SYS_OPEN, (long)path, 0x241 /* O_WRONLY|O_CREAT|O_TRUNC */, 0755, 0, 0);
    CHECK(fd >= 0);
    CHECK(write(fd, img, 120 + sizeof code) == (long)(120 + sizeof code));
    close(fd);
}

static void exec_big_bss(void) {
    char *argv[] = { "/tmp/sec_bigbss", NULL };
    __sc(SYS_EXECVE, (long)argv[0], (long)argv, 0, 0, 0);
    _exit(99);
}

static void exec_big_bss_limited(void) {
    struct k_rlim l = { 64ul << 20, 64ul << 20 };
    __sc(SYS_SETRLIMIT, 9 /* RLIMIT_AS */, (long)&l, 0, 0, 0);
    long r = __sc(SYS_EXECVE, (long)"/tmp/sec_bigbss", (long)(char *[]){ "/tmp/sec_bigbss", NULL }, 0, 0, 0);
    _exit(r == -ENOMEM ? 0 : 98);
}

static void test_elf_bss(void) {
    write_big_bss_elf("/tmp/sec_bigbss");
    CHECK(run_child(exec_big_bss, 20000) == 42);                /* 512 MiB of BSS on a 256 MiB machine: only touched pages exist */
    CHECK(run_child(exec_big_bss_limited, 20000) == 0);         /* and RLIMIT_AS is charged for it */
    unlink("/tmp/sec_bigbss");
}

//============================================================================
// M9: tmpfs ranges that overflow or exceed the page tree must not alias low pages
//============================================================================

static void test_tmpfs_fallocate(void) {
    int fd = (int)__sc(SYS_OPEN, (long)"/tmp/sec_falloc", 0x242 /* O_RDWR|O_CREAT|O_TRUNC */, 0600, 0, 0);
    char page[4096], back[4096];

    CHECK(fd >= 0);
    memset(page, 'Q', sizeof page);
    CHECK(__sc(SYS_PWRITE64, fd, (long)page, sizeof page, 0, 0) == (long)sizeof page);
    CHECK(__sc(SYS_FALLOCATE, fd, 0, 0, 0, 0) == -EINVAL);                         /* empty range */
    CHECK(__sc(SYS_FALLOCATE, fd, 0, -4096, 4096, 0) == -EINVAL);                  /* negative offset */
    CHECK(__sc(SYS_FALLOCATE, fd, 0, 0x7fffffffffffff00L, 0x1000, 0) == -EFBIG);   /* off + len wraps */
    CHECK(__sc(SYS_FALLOCATE, fd, 0, 1L << 62, 4096, 0) == -EFBIG);                /* beyond the page tree */
    CHECK(__sc(SYS_FALLOCATE, fd, 3 /* KEEP_SIZE|PUNCH_HOLE */, (1L << 39) * 1, 4096, 0) <= 0);
    CHECK(__sc(SYS_PREAD64, fd, (long)back, sizeof back, 0, 0) == (long)sizeof back);
    CHECK(!memcmp(page, back, sizeof back));                                       /* page 0 is untouched */
    close(fd);
    unlink("/tmp/sec_falloc");
}

//============================================================================
// M1: a listener bound to one address answers only that address
//============================================================================

static long inet_connect(int fd, unsigned char a, unsigned char b, unsigned char c, unsigned char d, unsigned short port) {
    struct { unsigned short fam; unsigned char port[2], ip[4]; unsigned char zero[8]; } sa = { 2, { (unsigned char)(port >> 8), (unsigned char)port }, { a, b, c, d }, { 0 } };
    return __sc(SYS_CONNECT, fd, (long)&sa, sizeof sa, 0, 0);
}

static void test_listener_bind_address(void) {
    struct { unsigned short fam; unsigned char port[2], ip[4]; unsigned char zero[8]; } sa = { 2, { 0x1f, 0x90 + 1 }, { 127, 0, 0, 1 }, { 0 } };
    int l = (int)__sc(SYS_SOCKET, 2, SOCK_STREAM, 0, 0, 0);

    CHECK(l >= 0);
    CHECK(__sc(SYS_BIND, l, (long)&sa, sizeof sa, 0, 0) == 0);
    CHECK(__sc(SYS_LISTEN, l, 4, 0, 0, 0) == 0);
    int c1 = (int)__sc(SYS_SOCKET, 2, SOCK_STREAM, 0, 0, 0), c2 = (int)__sc(SYS_SOCKET, 2, SOCK_STREAM, 0, 0, 0);
    CHECK(inet_connect(c1, 127, 0, 0, 2, 0x1f91) == -ECONNREFUSED);        /* same port, another local address */
    CHECK(inet_connect(c2, 127, 0, 0, 1, 0x1f91) == 0);
    close(c1); close(c2); close(l);
}

//============================================================================
// R3-L6: a closed connection whose peer keeps its window shut is reset after a few probes
//============================================================================

static void test_tcp_orphan_zero_window(void) {
    struct { unsigned short fam; unsigned char port[2], ip[4]; unsigned char zero[8]; } sa = { 2, { 0x1f, 0x93 }, { 127, 0, 0, 1 }, { 0 } };
    int l = (int)__sc(SYS_SOCKET, 2, SOCK_STREAM, 0, 0, 0), c = (int)__sc(SYS_SOCKET, 2, SOCK_STREAM, 0, 0, 0);
    static char buf[4096];
    long sent = 0, n, got = 0;

    CHECK(l >= 0 && c >= 0);
    CHECK(__sc(SYS_BIND, l, (long)&sa, sizeof sa, 0, 0) == 0);
    CHECK(__sc(SYS_LISTEN, l, 1, 0, 0, 0) == 0);
    CHECK(inet_connect(c, 127, 0, 0, 1, 0x1f93) == 0);
    int s = (int)__sc(SYS_ACCEPT, l, 0, 0, 0, 0);
    CHECK(s >= 0);
    for (int i = 0; i < 4096; i++) {                                    /* fill the peer's window and our send buffer */
        n = __sc(SYS_SENDTO, c, (long)buf, sizeof buf, MSG_DONTWAIT, 0);
        if (n <= 0) break;
        sent += n;
    }
    CHECK(n == -EAGAIN && sent > 0);
    close(c);                                                           /* unsent data left: the connection is orphaned */
    msleep(20000);                                                      /* guest time: probes, then the reset */
    while ((n = __sc(SYS_RECVFROM, s, (long)buf, sizeof buf, 0, 0)) > 0) got += n;
    printf("  orphan: sent %ld, received %ld, then %ld\n", sent, got, n);
    CHECK(n == -ECONNRESET);                                            /* not a clean end: the rest was never delivered */
    CHECK(got < sent);
    close(s);
    close(l);
}

typedef void (*test_fn)(void);

int main(int argc, char **argv) {
    static const struct { const char *name; test_fn fn; } tests[] = {
        { "accept_emfile", test_accept_emfile }, { "socketpair_emfile", test_socketpair_emfile },
        { "cmsg_wrap", test_cmsg_wrap }, { "scm_chain", test_scm_chain }, { "scm_listener_cycle", test_scm_listener_cycle },
        { "sigreturn_forged", test_sigreturn_forged }, { "clone_bases", test_clone_bases }, { "gsbase_race", test_gsbase_race }, { "clone_live_bases", test_clone_live_bases },
        { "fpu_sigreturn_race", test_fpu_sigreturn_race },
        { "virtio_liar", test_virtio_liar }, { "nmi_in_log", test_nmi_in_log }, { "vsock_connect_leak", test_vsock_connect_leak },
        { "unix_empty_messages", test_unix_empty_messages }, { "getdents_padding", test_getdents_padding },
        { "wait_nanosleep_edges", test_wait_nanosleep_edges }, { "elf_bss", test_elf_bss }, { "tmpfs_fallocate", test_tmpfs_fallocate }, { "listener_bind_address", test_listener_bind_address },
        { "tcp_orphan_zero_window", test_tcp_orphan_zero_window },
    };

    for (unsigned i = 0; i < sizeof tests / sizeof tests[0]; i++) {
        if (argc >= 2 && strcmp(argv[1], tests[i].name)) continue;
        printf("sec_test: %s\n", tests[i].name);
        fflush(stdout);                                         /* a crash must show which case it was */
        tests[i].fn();
    }
    return check_report("sec_test");
}
