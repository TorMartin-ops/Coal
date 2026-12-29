/**
 * @file syscall_proc.c
 * @brief Process system calls: exit, fork, execve, wait, kill, ids, sessions.
 */

#include <kernel/sync/bkl.h>
#include <kernel/debug/racecheck.h>
#include "syscall_internal.h"
#include <kernel/fs/procfs.h>
#include <kernel/sync/spinlock.h>
#include <kernel/process/scheduler.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/timer.h>

#define WUNTRACED   2
#define WALL_OPTIONS 0xE0000000u        /* __WNOTHREAD, __WALL, __WCLONE: threads and children are not told apart */
#define RUSAGE_SIZE 144                 /* struct rusage on x86_64 */

long sc_exit(int code) {
    thread_exit(PROC_EXITCODE(code));
}

long sc_exit_group(int code) {
    process_exit(PROC_EXITCODE(code));
}

/* vfork is a fork that shares the address space and suspends the parent until the child execs or exits. */
long sc_fork(void) {
    return process_fork(user_regs());
}

long sc_vfork(void) {
    return process_clone(&(struct clone_args){ .flags = CLONE_VM | CLONE_VFORK, .exit_signal = SIGCHLD }, user_regs());
}

long sc_clone(uint64_t flags, uintptr_t stack, uintptr_t ptid, uintptr_t ctid, uintptr_t tls) {
    struct clone_args a = { .flags = flags & ~0xffull, .parent_tid = ptid, .child_tid = ctid, .exit_signal = flags & 0xff,
                            .stack = stack, .tls = tls };

    return process_clone(&a, user_regs());
}

/* struct clone_args, versions 0 (64 bytes), 1 (+set_tid) and 2 (+cgroup). */
struct clone3_args {
    uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls, set_tid, set_tid_size, cgroup;
};
#define CLONE_ARGS_SIZE_VER0 64

long sc_clone3(uintptr_t uargs, size_t size) {
    struct clone3_args k = {0};

    if (size < CLONE_ARGS_SIZE_VER0 || size > PAGE_SIZE) return -EINVAL;
    if (copy_from_user(&k, (const void *)uargs, size < sizeof(k) ? size : sizeof(k)) != 0) return -EFAULT;
    if (k.set_tid_size || k.set_tid || k.cgroup || (k.flags >> 32) || k.exit_signal > 0xff) return -EINVAL;
    if (k.flags & 0xff) return -EINVAL;            /* the exit signal has its own field */
    if (!k.stack != !k.stack_size) return -EINVAL;
    struct clone_args a = { .flags = k.flags, .parent_tid = k.parent_tid, .child_tid = k.child_tid,
                            .exit_signal = (uint32_t)k.exit_signal, .stack = k.stack ? k.stack + k.stack_size : 0, .tls = k.tls };

    return process_clone(&a, user_regs());
}

long sc_execve(uintptr_t path, uintptr_t argv, uintptr_t envp) {
    char *kpath = kmalloc(PATH_MAX_SYS);
    exec_args_t args;
    struct kstat st;
    isr_frame_t *regs = user_regs();
    long err;

    if (!kpath) return -ENOMEM;
    err = copy_path_from_user((const char *)path, kpath, PATH_MAX_SYS);
    if (!err) procfs_follow_exe(kpath, PATH_MAX_SYS);           /* programs start themselves again by this name */
    if (!err) err = vfs_stat_at(NULL, kpath, LOOKUP_FOLLOW, &st);
    if (!err) err = S_ISDIR(st.st_mode) ? -EACCES : !S_ISREG(st.st_mode) ? -EACCES : 0;
    if (!err) err = vfs_access_at(NULL, kpath, MAY_EXEC, LOOKUP_FOLLOW, true);
    if (!err) err = exec_args_copy(argv, envp, &args);
    if (err) { kfree(kpath); return err; }

    err = process_execve(kpath, &args, regs);
    exec_args_free(&args);
    kfree(kpath);
    if (err == 0) {
        get_current_process()->tg->execed = true;
        cred_exec(get_current_process());
        proc_exec_reset(get_current_process());
        return regs->rax;               /* the new image's initial rax */
    }
    return err;
}

void proc_exec_reset(pcb_t *p) {
    for (int sig = 1; sig <= NSIG; sig++)           /* handlers do not survive execve, ignored signals stay ignored */
        if (p->sighand->act[sig].handler != SIG_IGN) p->sighand->act[sig] = (struct sigact){0};
    sys_close_on_exec();
    p->sigaltstack_sp = p->sigaltstack_size = 0;
}

long sc_wait4(int32_t pid, uintptr_t ustatus, uint32_t options, uintptr_t rusage) {
    int status = 0;

    if (pid == INT32_MIN) return -ESRCH;                /* -pid would overflow; Linux answers ESRCH as well */
    if (options & ~(uint32_t)(WNOHANG | WUNTRACED | WALL_OPTIONS)) return -EINVAL;
    if (ustatus && !access_ok(VERIFY_WRITE, (void *)ustatus, sizeof(status))) return -EFAULT;

    long r = process_waitpid(pid, &status, options & WNOHANG);
    if (r > 0 && ustatus && copy_to_user((void *)ustatus, &status, sizeof(status)) != 0)
        return -EFAULT;
    if (r > 0 && rusage) {
        char zero[RUSAGE_SIZE] = {0};
        if (copy_to_user((void *)rusage, zero, sizeof(zero)) != 0) return -EFAULT;
    }
    return r;
}

long sc_kill(int32_t pid, int sig) {
    return process_kill_from(pid, sig, get_current_process()->tg->tgid);
}

/* A thread of the caller's group, or of another one if tgid says so (0: any). */
static long signal_thread(int32_t tgid, int32_t tid, int sig) {
    long rc = -ESRCH;

    if (tid <= 0 || tgid < 0) return -EINVAL;
    if (sig < 0 || sig > NSIG) return -EINVAL;
    uintptr_t fl = tasklist_lock();
    pcb_t *t = process_find((uint32_t)tid);
    if (t && (!tgid || t->tg->tgid == (uint32_t)tgid)) {
        if (!signal_permitted(get_current_process(), sig, t->tg)) rc = -EPERM;
        else {
            if (sig) signal_send_thread_from(t, sig, (struct sigsrc){ SI_TKILL, get_current_process()->tg->tgid });
            rc = 0;
        }
    }
    tasklist_unlock(fl);
    return rc;
}

long sc_tkill(int32_t tid, int sig) { return signal_thread(0, tid, sig); }
long sc_tgkill(int32_t tgid, int32_t tid, int sig) { return tgid > 0 ? signal_thread(tgid, tid, sig) : -EINVAL; }

long sc_getpid(void)  { return get_current_process()->tg->tgid; }
long sc_gettid(void)  { return get_current_process()->pid; }
long sc_getppid(void) {
    tgroup_t *parent = get_current_process()->tg->parent;
    return parent ? parent->tgid : 0;
}

long sc_sched_yield(void) {
    yield();
    return 0;
}

#define PRIO_PROCESS 0

/* The kernel's getpriority returns 20 - nice, so that the result is never negative. */
long sc_getpriority(int which, uint32_t who) {
    pcb_t *p;

    if (which != PRIO_PROCESS) return -EINVAL;
    uintptr_t fl = tasklist_lock();        /* a pcb found by id can be freed under preemption */
    p = who ? process_find(who) : get_current_process();
    long r = p ? 20 - p->task.nice : -ESRCH;
    tasklist_unlock(fl);
    return r;
}

/* The caller's effective uid is the target's real or effective uid (Linux check_same_owner). */
static bool same_owner(const pcb_t *me, const pcb_t *t) {
    return cred_capable(me, CAP_SYS_NICE) || me->uid[1] == t->uid[0] || me->uid[1] == t->uid[1];
}

long sc_setpriority(int which, uint32_t who, int nice) {
    pcb_t *me = get_current_process(), *p;
    long rc = 0;

    if (which != PRIO_PROCESS) return -EINVAL;
    uintptr_t fl = tasklist_lock();
    p = who ? process_find(who) : me;
    if (!p) rc = -ESRCH;
    else if (!same_owner(me, p)) rc = -EPERM;
    else {
        int level = nice < -20 ? -20 : nice > 19 ? 19 : nice;

        if (level < p->task.nice && !cred_capable(me, CAP_SYS_NICE) && (uint64_t)(20 - level) > p->tg->rlim[RL_NICE].cur) rc = -EACCES;
        else scheduler_set_nice(&p->task, level);
    }
    tasklist_unlock(fl);
    return rc;
}

//============================================================================
// Sessions and process groups
//============================================================================

/* The group named by pid (0: the caller's); the tasklist lock must be held. */
static tgroup_t *target_group(uint32_t pid) {
    tgroup_t *tg = get_current_process()->tg;
    return pid == 0 || pid == tg->tgid ? tg : tg_find(pid);
}

long sc_setsid(void) { return process_setsid(get_current_process()); }

long sc_getsid(uint32_t pid) {
    uintptr_t fl = tasklist_lock();
    tgroup_t *t = target_group(pid);
    long r = t ? (long)t->sid : -ESRCH;
    tasklist_unlock(fl);
    return r;
}

long sc_setpgid(int32_t pid, int32_t pgid) {
    uintptr_t fl = tasklist_lock();
    tgroup_t *me = get_current_process()->tg, *t = target_group((uint32_t)pid);
    long r;

    if (pid < 0 || pgid < 0) r = -EINVAL;
    else if (!t || (t != me && t->parent != me)) r = -ESRCH;                  /* the caller or one of its children */
    else r = process_setpgid(me, t, pgid ? (uint32_t)pgid : t->tgid);
    tasklist_unlock(fl);
    return r;
}

long sc_getpgid(uint32_t pid) {
    uintptr_t fl = tasklist_lock();
    tgroup_t *t = target_group(pid);
    long r = t ? (long)t->pgid : -ESRCH;
    tasklist_unlock(fl);
    return r;
}

long sc_getpgrp(void) { return get_current_process()->tg->pgid; }

//============================================================================
// Resource limits (see rlimit.h)
//============================================================================

/* Another process's limits are the caller's to read or change only when it runs entirely as the caller's own real
 * user and group (Linux check_prlimit_permission). */
static bool prlimit_permitted(const pcb_t *me, const tgroup_t *g) {
    const pcb_t *t = g->threads;

    if (cred_capable(me, CAP_SYS_ADMIN) || !t) return true;           /* Linux: CAP_SYS_RESOURCE, which nobody has here */
    return me->uid[0] == t->uid[0] && me->uid[0] == t->uid[1] && me->uid[0] == t->uid[2] &&
           me->gid[0] == t->gid[0] && me->gid[0] == t->gid[1] && me->gid[0] == t->gid[2];
}

/* getrlimit, setrlimit and prlimit64 all use the 64-bit struct rlimit { cur, max }. */
long sc_prlimit64(uint32_t pid, uint32_t resource, uintptr_t unew, uintptr_t uold) {
    uint64_t nl[2], ol[2];

    if (unew && copy_from_user(nl, (const void *)unew, sizeof(nl)) != 0) return -EFAULT;
    uintptr_t fl = tasklist_lock();         /* the target must not be freed between lookup and use */
    tgroup_t *t = target_group(pid);
    long err = t ? rlimit_get(t, resource, &ol[0], &ol[1]) : -ESRCH;
    if (!err && t != get_current_process()->tg && !prlimit_permitted(get_current_process(), t)) err = -EPERM;
    if (!err && unew) err = rlimit_set(t, resource, nl[0], nl[1]);
    tasklist_unlock(fl);
    if (err) return err;
    if (uold && copy_to_user((void *)uold, ol, sizeof(ol)) != 0) return -EFAULT;
    return 0;
}

long sc_getrlimit(uint32_t resource, uintptr_t ulim) { return sc_prlimit64(0, resource, 0, ulim); }
long sc_setrlimit(uint32_t resource, uintptr_t ulim) { return sc_prlimit64(0, resource, ulim, 0); }

//============================================================================
// prctl, scheduling parameters, rusage, interval timers
//============================================================================

#define PR_SET_PDEATHSIG    1
#define PR_GET_PDEATHSIG    2
#define PR_GET_DUMPABLE     3
#define PR_SET_DUMPABLE     4
#define PR_SET_NAME         15
#define PR_GET_NAME         16
#define PR_SET_TIMERSLACK   29
#define PR_GET_TIMERSLACK   30
#define PR_SET_CHILD_SUBREAPER 36
#define PR_GET_CHILD_SUBREAPER 37
#define PR_SET_NO_NEW_PRIVS 38
#define PR_GET_NO_NEW_PRIVS 39

long sc_prctl(int op, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    pcb_t *p = get_current_process();
    char name[16];

    switch (op) {
    case PR_SET_PDEATHSIG:
        if (a2 > NSIG) return -EINVAL;
        p->tg->pdeath_sig = (uint8_t)a2;
        return 0;
    case PR_GET_PDEATHSIG: {
        int v = p->tg->pdeath_sig;
        return copy_to_user((void *)a2, &v, sizeof(v)) ? -EFAULT : 0;
    }
    case PR_SET_NAME:
        memset(name, 0, sizeof(name));
        for (size_t i = 0; i < sizeof(name) - 1; i++) {         /* up to 15 bytes, stopping at the NUL */
            if (copy_from_user(&name[i], (const char *)a2 + i, 1) != 0) return -EFAULT;
            if (!name[i]) break;
        }
        memcpy(p->name, name, sizeof(name));
        return 0;
    case PR_GET_NAME:
        return copy_to_user((void *)a2, p->name, sizeof(p->name)) ? -EFAULT : 0;
    case PR_GET_DUMPABLE: return 1;
    case PR_SET_DUMPABLE: return a2 > 1 ? -EINVAL : 0;
    case PR_SET_NO_NEW_PRIVS:
        if (a2 != 1) return -EINVAL;
        p->no_new_privs = true;
        return 0;
    case PR_GET_NO_NEW_PRIVS: return p->no_new_privs;
    case PR_SET_TIMERSLACK: return 0;
    case PR_GET_TIMERSLACK: return 50000;
    case PR_SET_CHILD_SUBREAPER: return 0;
    case PR_GET_CHILD_SUBREAPER: {
        int v = 0;
        return copy_to_user((void *)a2, &v, sizeof(v)) ? -EFAULT : 0;
    }
    default: return prctl_caps(op, a2, a3, a4, a5);
    }
}

/* One CPU, one policy: SCHED_OTHER. */
#define SCHED_FIFO 1
#define SCHED_RR   2
#define SCHED_IDLE 5

/* May the caller change the scheduling of thread pid (0: itself)? */
static bool owner_ok(int32_t pid) {
    pcb_t *me = get_current_process();
    uintptr_t f = tasklist_lock();
    pcb_t *t = pid ? process_find((uint32_t)pid) : me;
    bool ok = !t || same_owner(me, t);

    tasklist_unlock(f);
    return ok;
}

static long check_tid(int32_t pid) {
    if (pid < 0) return -EINVAL;
    uintptr_t f = tasklist_lock();
    bool ok = !pid || process_find((uint32_t)pid);
    tasklist_unlock(f);
    return ok ? 0 : -ESRCH;
}

long sc_sched_getaffinity(int32_t pid, size_t len, uintptr_t umask) {
    long rc = check_tid(pid);
    uint64_t mask = g_ncpus >= 64 ? ~0ull : (1ull << g_ncpus) - 1;     /* every CPU that runs tasks */

    if (rc) return rc;
    if (len < sizeof(mask) || (len & 7)) return -EINVAL;
    if (copy_to_user((void *)umask, &mask, sizeof(mask)) != 0) return -EFAULT;
    return sizeof(mask);
}

long sc_sched_setaffinity(int32_t pid, size_t len, uintptr_t umask) {
    long rc = check_tid(pid);

    if (!rc && !owner_ok(pid)) return -EPERM;
    uint64_t mask;

    if (rc) return rc;
    if (len < sizeof(mask)) return -EINVAL;
    if (copy_from_user(&mask, (const void *)umask, sizeof(mask)) != 0) return -EFAULT;
    return mask & 1 ? 0 : -EINVAL;
}

long sc_sched_getscheduler(int32_t pid) { return check_tid(pid); }       /* SCHED_OTHER == 0 */

long sc_sched_setscheduler(int32_t pid, int policy, uintptr_t uparam) {
    long rc = check_tid(pid);
    int prio;

    if (rc) return rc;
    if (!owner_ok(pid)) return -EPERM;
    if (copy_from_user(&prio, (const void *)uparam, sizeof(prio)) != 0) return -EFAULT;
    if (policy < 0 || policy > SCHED_IDLE || policy == 4) return -EINVAL;
    if (policy == SCHED_FIFO || policy == SCHED_RR) return -EPERM;      /* real-time policies are not provided */
    return prio ? -EINVAL : 0;
}

long sc_sched_getparam(int32_t pid, uintptr_t uparam) {
    long rc = check_tid(pid);
    int prio = 0;

    if (rc) return rc;
    return copy_to_user((void *)uparam, &prio, sizeof(prio)) ? -EFAULT : 0;
}

long sc_sched_setparam(int32_t pid, uintptr_t uparam) {
    long rc = check_tid(pid);
    int prio;

    if (rc) return rc;
    if (!owner_ok(pid)) return -EPERM;
    if (copy_from_user(&prio, (const void *)uparam, sizeof(prio)) != 0) return -EFAULT;
    return prio ? -EINVAL : 0;
}

long sc_sched_get_priority_max(int policy) {
    return policy == SCHED_FIFO || policy == SCHED_RR ? 99 : policy >= 0 && policy <= SCHED_IDLE && policy != 4 ? 0 : -EINVAL;
}

long sc_sched_get_priority_min(int policy) {
    return policy == SCHED_FIFO || policy == SCHED_RR ? 1 : policy >= 0 && policy <= SCHED_IDLE && policy != 4 ? 0 : -EINVAL;
}

long sc_sched_rr_get_interval(int32_t pid, uintptr_t uts) {
    long rc = check_tid(pid);
    struct linux_timespec ts = { 0, 0 };

    if (rc) return rc;
    return copy_to_user((void *)uts, &ts, sizeof(ts)) ? -EFAULT : 0;
}

#define RUSAGE_CHILDREN (-1)
#define RUSAGE_THREAD   1

long sc_getrusage(int who, uintptr_t uru) {
    pcb_t *p = get_current_process();
    uint64_t ns;
    int64_t ru[RUSAGE_SIZE / 8] = { 0 };

    if (who != 0 && who != RUSAGE_CHILDREN && who != RUSAGE_THREAD) return -EINVAL;
    if (who != RUSAGE_CHILDREN) scheduler_charge_current();
    if (who == RUSAGE_CHILDREN) ns = 0;
    else if (who == RUSAGE_THREAD) ns = RACE_BENIGN(p->cpu_ns);     /* one load of the thread's own count */
    else ns = rlimit_cpu_ns(p->tg);
    ru[0] = (int64_t)(ns / 1000000000ull);
    ru[1] = (int64_t)(ns % 1000000000ull / 1000);
    return copy_to_user((void *)uru, ru, sizeof(ru)) ? -EFAULT : 0;
}

#define ITIMER_REAL 0

static uint64_t itimer_left_ns(tgroup_t *tg) {
    if (!timer_pending(&tg->itimer_real)) return 0;
    /* timer_add() counts from the next whole millisecond, so the elapsed time is measured the same way */
    int32_t ms = (int32_t)(tg->itimer_real.expires - (uint32_t)((clock_ns() + 999999ull) / 1000000ull));
    return ms > 0 ? (uint64_t)ms * 1000000ull : 1000000ull;
}

static void itimer_put(uint64_t ns, struct linux_timeval *tv) {
    tv->tv_sec = (int64_t)(ns / 1000000000ull);
    tv->tv_usec = (int64_t)(ns % 1000000000ull / 1000);
}

long sc_getitimer(int which, uintptr_t uval) {
    tgroup_t *tg = get_current_process()->tg;
    struct linux_timeval v[2];

    if (which != ITIMER_REAL) return -EINVAL;
    itimer_put(tg->itimer_interval_ns, &v[0]);
    itimer_put(itimer_left_ns(tg), &v[1]);
    return copy_to_user((void *)uval, v, sizeof(v)) ? -EFAULT : 0;
}

static long itimer_set(tgroup_t *tg, uint64_t value_ns, uint64_t interval_ns) {
    timer_del(&tg->itimer_real);
    tg->itimer_interval_ns = interval_ns;
    if (value_ns) timer_add(&tg->itimer_real, (uint32_t)((value_ns + 999999) / 1000000));
    return 0;
}

long sc_setitimer(int which, uintptr_t unew, uintptr_t uold) {
    tgroup_t *tg = get_current_process()->tg;
    struct linux_timeval nv[2];

    if (which != ITIMER_REAL) return -EINVAL;
    if (uold) {
        long rc = sc_getitimer(which, uold);
        if (rc) return rc;
    }
    if (!unew) return -EFAULT;
    if (copy_from_user(nv, (const void *)unew, sizeof(nv)) != 0) return -EFAULT;
    for (int i = 0; i < 2; i++)
        if (nv[i].tv_sec < 0 || nv[i].tv_usec < 0 || nv[i].tv_usec >= 1000000) return -EINVAL;
    return itimer_set(tg, (uint64_t)nv[1].tv_sec * 1000000000ull + (uint64_t)nv[1].tv_usec * 1000,
                      (uint64_t)nv[0].tv_sec * 1000000000ull + (uint64_t)nv[0].tv_usec * 1000);
}

long sc_alarm(uint32_t sec) {
    tgroup_t *tg = get_current_process()->tg;
    uint64_t left = itimer_left_ns(tg);

    itimer_set(tg, (uint64_t)sec * 1000000000ull, 0);
    return (long)((left + 999999999ull) / 1000000000ull);
}
