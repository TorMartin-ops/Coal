/**
 * @file syscall.c
 * @brief The system call table and dispatcher (Linux x86_64 ABI).
 */

#include "syscall_internal.h"
#include <kernel/cpu/gdt.h>
#include <kernel/debug/lockdep.h>
#include <kernel/debug/racecheck.h>
#include <kernel/cpu/msr.h>
#include <kernel/process/futex.h>

extern void syscall_entry(void);
#ifdef COAL_DEBUG_KERNEL
#define SYS_COAL_KSAN_TEST 0x1000                       /* Coal-only: provokes sanitizer reports (kernel/debug/ksan_test.c) */
long sc_ksan_test(long op, long arg);
#endif

/* Cleared on entry: IF (a blocked call must not starve the timer; the dispatcher turns it on), TF, DF, AC (SMAP),
 * NT, IOPL, RF, VM. */
#define RFLAGS_SYSCALL_MASK 0x77700
/* SYSRET loads cs = STAR[63:48] + 16 and ss = STAR[63:48] + 8 (gdt.h). */
#define GDT_STAR_SYSRET     0x18

typedef long (*syscall_fn_t)(long, long, long, long, long, long);

/*
 * Handlers declare only the arguments they use, with the types the system call takes. The System V
 * calling convention lets the dispatcher always pass all six argument registers: a handler reads the
 * low bits of the ones it declares as 32-bit. Handlers that need the saved user registers (fork,
 * execve, signals) find them with user_regs().
 */
#define SC(fn) ((syscall_fn_t)(void (*)(void))(fn))

static const syscall_fn_t syscall_table[NR_SYSCALLS] = {
    [SYS_READ]              = SC(sc_read),
    [SYS_WRITE]             = SC(sc_write),
    [SYS_OPEN]              = SC(sc_open),
    [SYS_CLOSE]             = SC(sc_close),
    [SYS_STAT]              = SC(sc_stat),
    [SYS_FSTAT]             = SC(sc_fstat),
    [SYS_LSTAT]             = SC(sc_lstat),
    [SYS_POLL]              = SC(sc_poll),
    [SYS_LSEEK]             = SC(sc_lseek),
    [SYS_MMAP]              = SC(sc_mmap),
    [SYS_MPROTECT]          = SC(sc_mprotect),
    [SYS_MUNMAP]            = SC(sc_munmap),
    [SYS_BRK]               = SC(sc_brk),
    [SYS_RT_SIGACTION]      = SC(sc_rt_sigaction),
    [SYS_RT_SIGPROCMASK]    = SC(sc_rt_sigprocmask),
    [SYS_RT_SIGRETURN]      = SC(sc_rt_sigreturn),
    [SYS_IOCTL]             = SC(sc_ioctl),
    [SYS_PREAD64]           = SC(sc_pread64),
    [SYS_PWRITE64]          = SC(sc_pwrite64),
    [SYS_READV]             = SC(sc_readv),
    [SYS_WRITEV]            = SC(sc_writev),
    [SYS_ACCESS]            = SC(sc_access),
    [SYS_PIPE]              = SC(sc_pipe),
    [SYS_SELECT]            = SC(sc_select),
    [SYS_SCHED_YIELD]       = SC(sc_sched_yield),
    [SYS_MADVISE]           = SC(sc_madvise),
    [SYS_SHMGET]            = SC(sc_shmget),
    [SYS_SHMAT]             = SC(sc_shmat),
    [SYS_SHMCTL]            = SC(sc_shmctl),
    [SYS_SHMDT]             = SC(sc_shmdt),
    [SYS_DUP]               = SC(sc_dup),
    [SYS_DUP2]              = SC(sc_dup2),
    [SYS_DUP3]              = SC(sc_dup3),
    [SYS_NANOSLEEP]         = SC(sc_nanosleep),
    [SYS_GETPID]            = SC(sc_getpid),
    [SYS_SOCKET]            = SC(sc_socket),
    [SYS_CONNECT]           = SC(sc_connect),
    [SYS_ACCEPT]            = SC(sc_accept),
    [SYS_SENDTO]            = SC(sc_sendto),
    [SYS_RECVFROM]          = SC(sc_recvfrom),
    [SYS_SENDMSG]           = SC(sc_sendmsg),
    [SYS_RECVMSG]           = SC(sc_recvmsg),
    [SYS_SENDMMSG]          = SC(sc_sendmmsg),
    [SYS_RECVMMSG]          = SC(sc_recvmmsg),
    [SYS_SHUTDOWN]          = SC(sc_shutdown),
    [SYS_BIND]              = SC(sc_bind),
    [SYS_LISTEN]            = SC(sc_listen),
    [SYS_GETSOCKNAME]       = SC(sc_getsockname),
    [SYS_GETPEERNAME]       = SC(sc_getpeername),
    [SYS_SOCKETPAIR]        = SC(sc_socketpair),
    [SYS_SETSOCKOPT]        = SC(sc_setsockopt),
    [SYS_GETSOCKOPT]        = SC(sc_getsockopt),
    [SYS_CLONE]             = SC(sc_clone),
    [SYS_FORK]              = SC(sc_fork),
    [SYS_VFORK]             = SC(sc_vfork),
    [SYS_EXECVE]            = SC(sc_execve),
    [SYS_EXIT]              = SC(sc_exit),
    [SYS_WAIT4]             = SC(sc_wait4),
    [SYS_KILL]              = SC(sc_kill),
    [SYS_UNAME]             = SC(sc_uname),
    [SYS_FCNTL]             = SC(sc_fcntl),
    [SYS_FSYNC]             = SC(sc_fsync),
    [SYS_FDATASYNC]         = SC(sc_fsync),
    [SYS_GETCWD]            = SC(sc_getcwd),
    [SYS_CHDIR]             = SC(sc_chdir),
    [SYS_RENAME]            = SC(sc_rename),
    [SYS_MKDIR]             = SC(sc_mkdir),
    [SYS_RMDIR]             = SC(sc_rmdir),
    [SYS_CREAT]             = SC(sc_creat),
    [SYS_TRUNCATE]          = SC(sc_truncate),
    [SYS_FTRUNCATE]         = SC(sc_ftruncate),
    [SYS_CHMOD]             = SC(sc_chmod),
    [SYS_FCHMOD]            = SC(sc_fchmod),
    [SYS_CHOWN]             = SC(sc_chown),
    [SYS_FCHOWN]            = SC(sc_fchown),
    [SYS_LCHOWN]            = SC(sc_lchown),
    [SYS_UMASK]             = SC(sc_umask),
    [SYS_LINK]              = SC(sc_link),
    [SYS_UNLINK]            = SC(sc_unlink),
    [SYS_SYMLINK]           = SC(sc_symlink),
    [SYS_READLINK]          = SC(sc_readlink),
    [SYS_GETTIMEOFDAY]      = SC(sc_gettimeofday),
    [SYS_GETRLIMIT]         = SC(sc_getrlimit),
    [SYS_SYSINFO]           = SC(sc_sysinfo),
    [SYS_GETUID]            = SC(sc_getuid),
    [SYS_SYSLOG]            = SC(sc_syslog),
    [SYS_GETGID]            = SC(sc_getgid),
    [SYS_GETEUID]           = SC(sc_geteuid),
    [SYS_GETEGID]           = SC(sc_getegid),
    [SYS_SETUID]            = SC(sc_setuid),
    [SYS_SETGID]            = SC(sc_setgid),
    [SYS_CAPGET]            = SC(sc_capget),
    [SYS_CAPSET]            = SC(sc_capset),
    [SYS_GETGROUPS]         = SC(sc_getgroups),
    [SYS_SETGROUPS]         = SC(sc_setgroups),
    [SYS_SETREUID]          = SC(sc_setreuid),
    [SYS_SETREGID]          = SC(sc_setregid),
    [SYS_SETRESUID]         = SC(sc_setresuid),
    [SYS_GETRESUID]         = SC(sc_getresuid),
    [SYS_SETRESGID]         = SC(sc_setresgid),
    [SYS_GETRESGID]         = SC(sc_getresgid),
    [SYS_SETPGID]           = SC(sc_setpgid),
    [SYS_GETPPID]           = SC(sc_getppid),
    [SYS_GETPGRP]           = SC(sc_getpgrp),
    [SYS_SETSID]            = SC(sc_setsid),
    [SYS_GETPGID]           = SC(sc_getpgid),
    [SYS_GETSID]            = SC(sc_getsid),
    [SYS_SIGALTSTACK]       = SC(sc_sigaltstack),
    [SYS_UTIME]             = SC(sc_utime),
    [SYS_STATFS]            = SC(sc_statfs),
    [SYS_FSTATFS]           = SC(sc_fstatfs),
    [SYS_GETPRIORITY]       = SC(sc_getpriority),
    [SYS_SETPRIORITY]       = SC(sc_setpriority),
    [SYS_ARCH_PRCTL]        = SC(sc_arch_prctl),
    [SYS_SETRLIMIT]         = SC(sc_setrlimit),
    [SYS_CHROOT]            = SC(sc_root_only),
    [SYS_SETTIMEOFDAY]      = SC(sc_root_only),
    [SYS_SETHOSTNAME]       = SC(sc_root_only),
    [SYS_SETDOMAINNAME]     = SC(sc_root_only),
    [SYS_CLOCK_SETTIME]     = SC(sc_root_only),
    [SYS_SYNC]              = SC(sc_sync),
    [SYS_MOUNT]             = SC(sc_mount),
    [SYS_UMOUNT2]           = SC(sc_umount2),
    [SYS_REBOOT]            = SC(sc_reboot),
    [SYS_GETTID]            = SC(sc_gettid),
    [SYS_TKILL]             = SC(sc_tkill),
    [SYS_TIME]              = SC(sc_time),
    [SYS_GETDENTS64]        = SC(sc_getdents64),
    [SYS_SET_TID_ADDRESS]   = SC(sc_set_tid_address),
    [SYS_CLOCK_GETTIME]     = SC(sc_clock_gettime),
    [SYS_CLOCK_GETRES]      = SC(sc_clock_getres),
    [SYS_CLOCK_NANOSLEEP]   = SC(sc_clock_nanosleep),
    [SYS_EXIT_GROUP]        = SC(sc_exit_group),
    [SYS_TGKILL]            = SC(sc_tgkill),
    [SYS_OPENAT]            = SC(sc_openat),
    [SYS_NEWFSTATAT]        = SC(sc_newfstatat),
    [SYS_PSELECT6]          = SC(sc_pselect6),
    [SYS_ACCEPT4]           = SC(sc_accept4),
    [SYS_PIPE2]             = SC(sc_pipe2),
    [SYS_PRLIMIT64]         = SC(sc_prlimit64),
    [SYS_FUTEX]             = SC(do_futex),
    [SYS_SET_ROBUST_LIST]   = SC(sc_set_robust_list),
    [SYS_GET_ROBUST_LIST]   = SC(sc_get_robust_list),
    [SYS_CLONE3]            = SC(sc_clone3),
    [SYS_GETRANDOM]         = SC(sc_getrandom),
    [SYS_GETITIMER] = SC(sc_getitimer),
    [SYS_ALARM] = SC(sc_alarm),
    [SYS_SETITIMER] = SC(sc_setitimer),
    [SYS_GETRUSAGE] = SC(sc_getrusage),
    [SYS_SCHED_SETPARAM] = SC(sc_sched_setparam),
    [SYS_SCHED_GETPARAM] = SC(sc_sched_getparam),
    [SYS_SCHED_SETSCHEDULER] = SC(sc_sched_setscheduler),
    [SYS_SCHED_GETSCHEDULER] = SC(sc_sched_getscheduler),
    [SYS_SCHED_GET_PRIORITY_MAX] = SC(sc_sched_get_priority_max),
    [SYS_SCHED_GET_PRIORITY_MIN] = SC(sc_sched_get_priority_min),
    [SYS_SCHED_RR_GET_INTERVAL] = SC(sc_sched_rr_get_interval),
    [SYS_MLOCK] = SC(sc_mlock),
    [SYS_MUNLOCK] = SC(sc_munlock),
    [SYS_MLOCKALL] = SC(sc_mlockall),
    [SYS_MUNLOCKALL] = SC(sc_munlockall),
    [SYS_PRCTL] = SC(sc_prctl),
    [SYS_SCHED_SETAFFINITY] = SC(sc_sched_setaffinity),
    [SYS_SCHED_GETAFFINITY] = SC(sc_sched_getaffinity),
    [SYS_MREMAP] = SC(sc_mremap),
    [SYS_MSYNC] = SC(sc_msync),
    [SYS_MINCORE] = SC(sc_mincore),
    [SYS_PAUSE] = SC(sc_pause),
    [SYS_RT_SIGPENDING] = SC(sc_rt_sigpending),
    [SYS_RT_SIGTIMEDWAIT] = SC(sc_rt_sigtimedwait),
    [SYS_RT_SIGSUSPEND] = SC(sc_rt_sigsuspend),
    [SYS_EPOLL_CREATE] = SC(sc_epoll_create),
    [SYS_EPOLL_WAIT] = SC(sc_epoll_wait),
    [SYS_EPOLL_CTL] = SC(sc_epoll_ctl),
    [SYS_PPOLL] = SC(sc_ppoll),
    [SYS_EPOLL_PWAIT] = SC(sc_epoll_pwait),
    [SYS_SIGNALFD] = SC(sc_signalfd),
    [SYS_TIMERFD_CREATE] = SC(sc_timerfd_create),
    [SYS_EVENTFD] = SC(sc_eventfd),
    [SYS_TIMERFD_SETTIME] = SC(sc_timerfd_settime),
    [SYS_TIMERFD_GETTIME] = SC(sc_timerfd_gettime),
    [SYS_SIGNALFD4] = SC(sc_signalfd4),
    [SYS_EVENTFD2] = SC(sc_eventfd2),
    [SYS_EPOLL_CREATE1] = SC(sc_epoll_create1),
    [SYS_EPOLL_PWAIT2] = SC(sc_epoll_pwait2),
    [SYS_SENDFILE]          = SC(sc_sendfile),
    [SYS_FLOCK]             = SC(sc_flock),
    [SYS_FCHDIR]            = SC(sc_fchdir),
    [SYS_MKNOD]             = SC(sc_mknod),
    [SYS_UTIMES]            = SC(sc_utimes),
    [SYS_FUTIMESAT]         = SC(sc_futimesat),
    [SYS_MKDIRAT]           = SC(sc_mkdirat),
    [SYS_MKNODAT]           = SC(sc_mknodat),
    [SYS_FCHOWNAT]          = SC(sc_fchownat),
    [SYS_UNLINKAT]          = SC(sc_unlinkat),
    [SYS_RENAMEAT]          = SC(sc_renameat),
    [SYS_LINKAT]            = SC(sc_linkat),
    [SYS_SYMLINKAT]         = SC(sc_symlinkat),
    [SYS_READLINKAT]        = SC(sc_readlinkat),
    [SYS_FCHMODAT]          = SC(sc_fchmodat),
    [SYS_FACCESSAT]         = SC(sc_faccessat),
    [SYS_UTIMENSAT]         = SC(sc_utimensat),
    [SYS_FALLOCATE]         = SC(sc_fallocate),
    [SYS_SETXATTR] = SC(sc_setxattr),
    [SYS_LSETXATTR] = SC(sc_lsetxattr),
    [SYS_FSETXATTR] = SC(sc_fsetxattr),
    [SYS_GETXATTR] = SC(sc_getxattr),
    [SYS_LGETXATTR] = SC(sc_lgetxattr),
    [SYS_FGETXATTR] = SC(sc_fgetxattr),
    [SYS_LISTXATTR] = SC(sc_listxattr),
    [SYS_LLISTXATTR] = SC(sc_llistxattr),
    [SYS_FLISTXATTR] = SC(sc_flistxattr),
    [SYS_REMOVEXATTR] = SC(sc_removexattr),
    [SYS_LREMOVEXATTR] = SC(sc_lremovexattr),
    [SYS_FREMOVEXATTR] = SC(sc_fremovexattr),
    [SYS_PREADV]            = SC(sc_preadv),
    [SYS_PWRITEV]           = SC(sc_pwritev),
    [SYS_SYNCFS]            = SC(sc_syncfs),
    [SYS_RENAMEAT2]         = SC(sc_renameat2),
    [SYS_COPY_FILE_RANGE]   = SC(sc_copy_file_range),
    [SYS_PREADV2]           = SC(sc_preadv2),
    [SYS_PWRITEV2]          = SC(sc_pwritev2),
    [SYS_STATX]             = SC(sc_statx),
    [SYS_CLOSE_RANGE]       = SC(sc_close_range),
    [SYS_FACCESSAT2]        = SC(sc_faccessat2),
    [SYS_FCHMODAT2]         = SC(sc_fchmodat2),
};

/* Calls that restart after a SA_RESTART handler (signal(7)). poll, nanosleep and select never do. */
static bool restartable(uint32_t nr) {
    switch (nr) {
    case SYS_READ: case SYS_WRITE: case SYS_READV: case SYS_WRITEV: case SYS_WAIT4:
    case SYS_ACCEPT: case SYS_ACCEPT4: case SYS_SENDTO: case SYS_SENDMSG: case SYS_RECVFROM: case SYS_RECVMSG:
    case SYS_SENDMMSG: case SYS_RECVMMSG:
        return true;
    default:
        return false;
    }
}

void syscall_dispatch(isr_frame_t *r) {
    uint64_t nr = r->rax;
    syscall_fn_t fn = nr < NR_SYSCALLS ? syscall_table[nr] : NULL;
#ifdef COAL_DEBUG_KERNEL
    if (nr == SYS_COAL_KSAN_TEST)
        fn = SC(sc_ksan_test);
#endif
    long rc = fn ? fn(r->rdi, r->rsi, r->rdx, r->r10, r->r8, r->r9) : -ENOSYS;

    r->rax = rc;
    lockdep_no_locks("system call exit");

    pcb_t *p = get_current_process();       /* the common case, no signal and no temporary mask, takes three loads */
    /* A first look, with interrupts on, that knows the system call's result (a restart after -EINTR); a signal that arrives after
     * it is delivered by syscall_exit_work(), which looks again with interrupts off. */
    if (RACE_BENIGN(p->pending_signals | p->tg->shared_pending)) signal_return_to_user(r, rc == -EINTR && restartable(nr) ? (int)nr : SIGNAL_NO_RESTART);
    if (p->sig_restore) signal_mask_restore();
}

/* The last step before sysret, entered with interrupts off and left with them off, so nothing else runs between its last look and
 * the return to user mode. syscall_dispatch() looks for signals with interrupts on, and the entry code then made the due task
 * switch: a clock event after that look, or the switch itself, let another task send this one a signal, and the task went back to
 * user mode with the signal pending. One that made no further system call, with nothing else runnable (no slice timer), never
 * received it (threads/sig_exit). Here the switch is made and the signals are looked for again until a look with interrupts off
 * finds none; they are delivered with interrupts on, as syscall_dispatch() delivers them. A pass that took no signal while the
 * deliverable set stayed the same (an action changed under a pending signal: nothing can take it) ends the loop, as before. */
static __attribute__((noinline)) void exit_work_slow(isr_frame_t *r, pcb_t *p) {
    for (;;) {
        uint64_t ready;
        bool took;

        if (need_resched()) schedule();             /* returns with interrupts off */
        ready = signal_ready(p);
        if (!ready) {
            if (need_resched()) continue;
            return;
        }
        asm volatile("sti" ::: "memory");
        took = signal_return_to_user(r, SIGNAL_NO_RESTART);
        asm volatile("cli" ::: "memory");
        if (!took && signal_ready(p) == ready && !need_resched()) return;
    }
}

void syscall_exit_work(isr_frame_t *r) {
    pcb_t *p = cpu_current()->process;              /* a system call's task; interrupts are off, so it stays on this CPU */

    /* The common case, nothing due: a handful of loads, no call (null_syscall paid 52 instructions for the general loop). */
    if (__builtin_expect(!need_resched() && !((p->pending_signals | p->tg->shared_pending) & ~p->sig_blocked), 1)) return;
    exit_work_slow(r, p);
}

void syscall_init(void) {
    wrmsr(MSR_STAR, ((uint64_t)GDT_STAR_SYSRET << 48) | ((uint64_t)KERNEL_CODE_SELECTOR << 32));
    wrmsr(MSR_LSTAR, (uint64_t)syscall_entry);
    wrmsr(MSR_FMASK, RFLAGS_SYSCALL_MASK);
}
