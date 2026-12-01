/**
 * @file process.h
 * @brief Processes: PCB, fork/execve/exit/wait
 */
#ifndef PROCESS_H
#define PROCESS_H

#include <kernel/core/types.h>
#include <kernel/cpu/isr_frame.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/mm.h>
#include <kernel/cpu/vdso_abi.h>
#include <kernel/process/rlimit.h>
#include <kernel/process/scheduler.h>
#include <kernel/sync/spinlock.h>
#include <kernel/process/signal.h>
#include <kernel/drivers/wait.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/sys_file.h>

struct mm_struct;

#define NSIG 64

#define KSTACK_PAGES        4
void process_kstack_slots(unsigned *high, unsigned *total);
#define PROCESS_KSTACK_SIZE (KSTACK_PAGES * PAGE_SIZE)

/* User address space layout (see paging.h and vdso_abi.h). The stack VMA grows down from the top. */
#define USER_STACK_TOP          VVAR_BASE
#define USER_STACK_BOTTOM       (USER_STACK_TOP - MM_STACK_MAX)
#define USER_ARG_MAX            (128 * 1024)

/* waitpid options */
#define WNOHANG 1

struct sigact { uintptr_t handler; uint64_t flags; uintptr_t restorer; uint64_t mask; };    /* = struct linux_sigaction */

/* State a thread shares with others through clone flags. Each is reference counted: the last put frees it. */
struct sighand { int refs; struct sigact act[NSIG + 1]; };    /* CLONE_SIGHAND, indexed by signal number */
struct fs_info { int refs; uint32_t umask; struct path cwd; };    /* CLONE_FS */

struct pcb;

/**
 * A thread group: what Linux calls a process. Threads (pcb_t) point at it; the group outlives its last thread
 * until the parent has waited for it. Its id is the tgid, the id of the first thread. Everything the tasklist lock
 * protects (links, thread list, exit state, shared pending set) is marked below.
 */
typedef struct tgroup {
    uint32_t tgid;
    uint32_t pgid, sid;
    struct tgroup *parent, *children, *sibling;     /* tasklist lock */
    struct tgroup *all_next, *dead_next;
    struct pcb *threads;                            /* live threads, linked by thread_next */
    uint32_t nr_live;
    bool     zombie;                                /* every thread has exited; waiting to be reaped */
    bool     group_exit;                            /* exit_group() or a fatal signal: the others are being killed */
    bool     execed;                                /* has run execve: setpgid on it is refused (Linux: EACCES) */
    bool     oom_victim;                            /* chosen by the OOM killer; its memory is on the way back */
    int      exit_status;                           /* Linux wait status encoding */
    uint32_t exit_signal;                           /* sent to the parent when the group dies (SIGCHLD for fork) */
    uint8_t  pdeath_sig;                            /* PR_SET_PDEATHSIG: signal for this group when its parent dies */
    struct sigsrc sig_src[NSIG + 1];                /* sender of each pending signal in shared_pending */
    uint64_t shared_pending;                        /* signals aimed at the group, taken by any thread that accepts them */
    drv_waitq_t child_wait;                         /* wait4 and execve sleep here */
    struct rlim rlim[RL_COUNT];
    uint32_t cpu_ms, cpu_next;                      /* CPU time used by all threads; the time at which rlimit_charge() acts */
    uint32_t cpu_ns_rem;                            /* nanoseconds below one millisecond of cpu_ms */
    uint32_t rl_hits;                               /* RL_HIT() mask of limits that stopped this process or a child */
    struct ktimer itimer_real;                      /* setitimer(ITIMER_REAL), alarm */
    uint64_t itimer_interval_ns;
    char     name[16];                              /* of the last thread, for a zombie's /proc entry */
    char     cmdline[128];                          /* argv, NUL separated (for /proc) */
    uint32_t cmdline_len;
    char     exe[256];                              /* absolute path of the executable (readlink /proc/<pid>/exe) */
} tgroup_t;

typedef struct pcb {
    tcb_t task;                       /* scheduling state; task.process == this */

    uint32_t pid;                     /* thread id; getpid() reports tg->tgid */
    tgroup_t *tg;
    struct pcb *thread_next;          /* threads of one group (tasklist lock) */
    struct pcb *all_next;             /* list of every thread */
    struct pcb *dead_next;            /* list of exited threads waiting for their stack to be freed */
    bool     exiting;                 /* thread_exit() has started */
    bool     exec_kill;               /* execve() in another thread wants this one gone without a group exit */
    uint8_t  *fpu_raw, *fpu;          /* FPU save area (fpu is 16-byte aligned inside fpu_raw), see fpu.c */
    bool     fpu_valid;               /* the save area holds state to load on first FPU use */
    uint64_t pending_signals;         /* signals aimed at this thread (atomic ops) */
    struct sigsrc sig_src[NSIG + 1];  /* sender of each signal in pending_signals */
    struct sigsrc sig_claimed;        /* sender of the signal signal_claim() returned last */
    uint64_t sig_blocked;             /* blocked signal mask (bit n-1 = signal n) */
    uint64_t sig_waiting;             /* signals being waited for in rt_sigtimedwait (not dropped when ignored) */
    uint64_t sig_saved;               /* mask to restore when sig_restore is set (pselect6) */
    bool     sig_restore;
    struct sighand *sighand;

    uint64_t cpu_ns;                  /* CPU time of this thread */
    uint64_t fs_base, gs_base;        /* user FS and GS bases (arch_prctl), loaded on every switch */
    uintptr_t sigaltstack_sp;         /* sigaltstack: 0 when none */
    size_t   sigaltstack_size;
    uintptr_t clear_child_tid;        /* CLONE_CHILD_CLEARTID / set_tid_address: zeroed and futex-woken at exit */
    uintptr_t robust_list;            /* set_robust_list: struct robust_list_head in user space */
    size_t   robust_len;
    struct pcb *vfork_parent;         /* CLONE_VFORK: the parent sleeps until this task execs or exits */
    drv_waitq_t vfork_wait;
    bool     vfork_pending;
    uint32_t uid[3], gid[3];          /* real, effective, saved */
    bool     no_new_privs;
    void    *unix_release;            /* net/unix.c: the descriptor releases in progress on this task, so they do not nest */

    struct fs_info *fs;
    struct files_struct *files;       /* descriptor table, shared by tasks created with CLONE_FILES */
    char     name[16];                /* PR_SET_NAME; the basename of the executable at exec */
    struct mm_struct *mm;
    void    *page_directory_phys;     /* PML4, physical; NULL for kernel tasks: they run on any directory */


    void    *kernel_stack_vaddr_top;
} pcb_t;

pcb_t *get_current_process(void);

/** Credentials: euid 0 is the superuser and passes every check below (there are no capability sets). */
static inline bool cred_is_root(const pcb_t *p) { return p->uid[1] == 0; }

/** The register frame the current task entered the kernel with (a system call or interrupt from user mode). */
static inline isr_frame_t *user_regs_of(pcb_t *p) { return (isr_frame_t *)p->kernel_stack_vaddr_top - 1; }

/* The task list, the groups and everything linked into them are protected by the tasklist lock (interrupts off
 * while it is held). pcb pointers from process_find() and tg_find() are valid until it is released. */
uintptr_t tasklist_lock(void);
void tasklist_unlock(uintptr_t flags);
pcb_t *process_find(uint32_t tid);          /* a thread by its id */
tgroup_t *tg_find(uint32_t tgid);           /* a thread group by its id, zombies included */
pcb_t *process_all(void);                   /* head of the list of every thread, linked by all_next */
tgroup_t *tg_all(void);                     /* head of the list of every group, linked by all_next */

/** Loads path as a new process (argv = {path}). The caller schedules it. */
pcb_t *create_user_process(const char *path);

/** Starts a kernel thread: a process without user space that runs entry() (which must not return). */
pcb_t *process_spawn_kernel(const char *name, void (*entry)(void));

/** clone() flags (Linux values) and the arguments clone and clone3 share. */
#define CLONE_VM             0x00000100ul
#define CLONE_FS             0x00000200ul
#define CLONE_FILES          0x00000400ul
#define CLONE_SIGHAND        0x00000800ul
#define CLONE_PIDFD          0x00001000ul
#define CLONE_PTRACE         0x00002000ul
#define CLONE_VFORK          0x00004000ul
#define CLONE_PARENT         0x00008000ul
#define CLONE_THREAD         0x00010000ul
#define CLONE_NEWNS          0x00020000ul
#define CLONE_SYSVSEM        0x00040000ul
#define CLONE_SETTLS         0x00080000ul
#define CLONE_PARENT_SETTID  0x00100000ul
#define CLONE_CHILD_CLEARTID 0x00200000ul
#define CLONE_DETACHED       0x00400000ul
#define CLONE_UNTRACED       0x00800000ul
#define CLONE_CHILD_SETTID   0x01000000ul
#define CLONE_IO             0x80000000ul

struct clone_args {
    uint64_t flags;
    uintptr_t parent_tid, child_tid;    /* user addresses for CLONE_PARENT_SETTID, CLONE_CHILD_SETTID/CLEARTID */
    uint32_t exit_signal;
    uintptr_t stack;                    /* initial rsp of the child, 0: keep the parent's */
    uint64_t tls;
};

/**
 * Linux clone(): a new thread (CLONE_THREAD) or process that shares what the flags name and copies the rest.
 * The child resumes from the same frame with rax = 0.
 * @return the child's thread id, or -errno
 */
long process_clone(const struct clone_args *args, const isr_frame_t *regs);
static inline long process_fork(const isr_frame_t *regs) {
    return process_clone(&(struct clone_args){ .exit_signal = 17 /* SIGCHLD */ }, regs);
}

/**
 * Linux execve() for kernel-resident argv/envp (NULL-terminated). On success
 * rewrites *regs to enter the new image; on failure the old image is intact.
 * Other threads of the group are killed once the new image is built.
 * @return 0 or -errno
 */
int process_execve(const char *path, const char *const *argv, const char *const *envp,
                   isr_frame_t *regs);

/** exit_group(), a fatal signal or a fault: ends every thread of the group. status is a wait status. */
void process_exit(int status) __attribute__((noreturn));
/** exit(): ends the calling thread; the last thread ends the group with status. */
void thread_exit(int status) __attribute__((noreturn));
#define PROC_EXITCODE(code) (((code) & 0xff) << 8)

/**
 * Linux wait4() semantics for pid > 0, -1, 0 (own group) and < -1 (group).
 * Blocks unless WNOHANG. Stores the wait status in *status if non-NULL.
 * @return reaped pid, 0 (WNOHANG, nothing ready) or -errno
 */
int process_waitpid(int pid, int *status, int options);

/** execve: kills the other threads of the group and waits until they are gone; the caller takes over the group id. */
int process_de_thread(pcb_t *me);
/** The vfork parent of p, if any, may run again (p has its own address space or is gone). */
void process_vfork_release(pcb_t *p);

/** Frees the PCB and kernel stack of threads that have exited. */
void process_reap_orphans(void);

int process_setsid(pcb_t *proc);
int process_setpgid(tgroup_t *me, tgroup_t *t, uint32_t pgid);   /* tasklist lock held */

/** Sends sig (1..NSIG, or 0 to probe) to the thread group pid, or to every group of a process group for pid <= 0. */
int process_kill(int pid, int sig);
/** kill(2) from user space: siginfo says SI_USER from group `from`. */
int process_kill_from(int pid, int sig, uint32_t from);

/* Reference counted state shared through clone flags. */
void sighand_put(struct sighand *h);
void fs_put(struct fs_info *fs);

#endif
