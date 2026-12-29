/**
 * @file scheduler.h
 * @brief EEVDF scheduler (Earliest Eligible Virtual Deadline First). Single CPU; all state is
 *        protected by disabling interrupts. See scheduler.c for the algorithm.
 */
#ifndef SCHEDULER_H
#define SCHEDULER_H

#include <kernel/core/types.h>
#include <kernel/cpu/percpu.h>
#include <kernel/debug/lockdep.h>
#include <kernel/lib/rbtree.h>
#include <kernel/drivers/timer/timer.h>

#define NICE_MIN (-20)
#define NICE_MAX 19

struct pcb;

typedef enum {
    TASK_READY,     /* on a run queue */
    TASK_RUNNING,
    TASK_BLOCKED,   /* waiting for scheduler_unblock_task() */
    TASK_SLEEPING,  /* waiting for its sleep timer */
    TASK_ZOMBIE     /* exited, waiting to be reaped */
} task_state_t;

enum { RQ_NONE, RQ_READY, RQ_PENDING };

typedef struct tcb {
    struct rb_node rb;          /* node of the run queue tree named by `queue` */
    struct pcb  *process;
    uint64_t    *context;       /* saved kernel RSP (see switch.asm) */
    task_state_t state;
    int8_t       nice;
    uint8_t      queue;         /* RQ_* */
    struct task_fault { uint64_t rip, addr, pte; uint32_t count; } kfault;   /* the last kernel-mode fault on a user address (paging_fault.c): a loop guard */
    volatile bool on_cpu;       /* running on a CPU, or switched away but not yet finished (scheduler_finish_switch): its stack is in use */
    uint8_t      cpu;           /* the CPU whose run queue holds the task, or ran it last */
    uint8_t      bkl_depth;     /* big kernel lock depth the task had when it left the CPU (1: schedule() holds it); 0 while it runs */
    bool         protect;       /* keeps the CPU until its virtual deadline passes */
    uint32_t     weight, inv_weight;    /* Linux prio_to_weight, and 2^32 / weight */
    uint32_t     slice_ns;      /* requested time slice: short for tasks that sleep a lot */
    uint32_t     ran_ns;        /* CPU time since the task last got the CPU */
    uint64_t     vruntime;      /* virtual time received: CPU time scaled by 1024 / weight */
    uint64_t     deadline;      /* virtual time by which the current slice should be done */
    int64_t      vlag;          /* virtual lag kept while the task is not runnable */
    uint64_t     exec_start;    /* clock_ns() when the task last started or was accounted */
    struct ktimer sleep_timer;
    struct tcb  *wait_next;     /* driver wait queue link (drivers/wait.h) */
    struct drv_waitq *wait_q;   /* the queue the task sits on, NULL when none */
    void        *wait_mutex;    /* the mutex_t the task is queued for (stall dump), NULL when none */
#ifdef COAL_DEBUG_KERNEL
    struct lockdep_state ld;    /* lock checker state while the task is switched out */
#endif
#ifdef COAL_RACECHECK
    uint8_t      rc_busy;       /* the race checker has preempted the task at a watched access (racecheck.c) */
    uint8_t      rc_force;      /* the next schedule() takes another task if one is queued, whatever the deadlines */
    uint8_t      rc_off;        /* inside RACE_BENIGN: accesses are not checked */
    uint8_t      rc_mutexes;    /* mutexes the task holds */
#endif
} tcb_t;

/** Creates the idle task. Call once, before any task is added. */
void scheduler_init(void);

/** Test hook (reboot COAL_REBOOT_CMD_PINGPONG, test bkl_pingpong): the first two callers wake each other inside the kernel, on the
 *  CPU of whichever woke last, for `ms` milliseconds (at most 10 s) without returning to user mode. Returns the rounds this caller
 *  did; -EBUSY for a third caller. */
long scheduler_pingpong_test(uint32_t ms);

/** Test hook (reboot COAL_REBOOT_CMD_CPUCHECK, test sched_migrate): for `ms` (at most 1000) the caller stays in the kernel with
 *  interrupts on, yields and sleeps, and checks after every step that what it reads of "this CPU" belongs to the CPU it is on now: the big
 *  kernel lock is held, and this_cpu() names the CPU whose current task is the caller. Returns the number of times it found itself
 *  on another CPU, capped at SCHED_CPUCHECK_MOVES, with SCHED_CPUCHECK_BKL or SCHED_CPUCHECK_PTR set when a check failed. */
#define SCHED_CPUCHECK_MOVES 0xFFFFF
#define SCHED_CPUCHECK_BKL   0x100000
#define SCHED_CPUCHECK_PTR   0x200000
long scheduler_cpucheck_test(uint32_t ms);

/** Number of task switches so far: the stall watchdog's sign of life. */
extern uint64_t g_switch_count;

/** Switches to the first task and never returns. */
void scheduler_start(void) __attribute__((noreturn));

/** An application processor joins the scheduler as the idle task of its CPU (after smp_init said go). Never returns. */
void scheduler_ap_enter(uint32_t idx, void *stack_top) __attribute__((noreturn));

/** Makes a new task runnable (it inherits proc->task.nice). Returns 0. */
int scheduler_add_task(struct pcb *proc);

/** Picks the next task and switches to it. Callable from tasks and from interrupt handlers. */
void schedule(void);

/** Gives up the CPU but stays runnable. */
void yield(void);

/** Sleeps for at least ms milliseconds (no busy wait). */
void sleep_ms(uint32_t ms);

/**
 * Wakes a task that set its state to TASK_BLOCKED. Safe if the task has not
 * called schedule() yet and for tasks that are not blocked (no-op).
 */
void scheduler_unblock_task(tcb_t *task);

/** Wakes a blocked or sleeping task so it can notice a pending signal. */
void scheduler_wake(tcb_t *task);

/** Marks the current task a zombie and switches away for good. */
void scheduler_exit_current(void) __attribute__((noreturn));

/** Clock event hook (timer.c): wheel timers have run; enforces time slices. May switch tasks. */
void scheduler_timer_event(uint64_t now_ns);
/** Nanoseconds CPU cpu has run tasks since boot; *now is the clock at that moment, the rest of it was idle. */
uint64_t scheduler_cpu_busy_ns(uint32_t cpu, uint64_t *now);
uint32_t scheduler_nr_running(void);     /* runnable tasks, the running ones included */
void scheduler_charge_current(void);      /* up to now: the CPU time of the running task, for a read of its own CPU clock */

/** Sets the nice value (clamped to NICE_MIN..NICE_MAX); the CPU share follows the Linux weight table. */
void scheduler_set_nice(tcb_t *task, int nice);

tcb_t *get_current_task(void);

/** True once scheduler_start() has switched to the first task. */
bool scheduler_is_ready(void);
/** Logs the run queue sums (diagnostics). */
void scheduler_log_state(void);

/* A better task is runnable on this CPU: polled by syscall.asm and the interrupt exit on return to user mode. One instruction
 * each, so code with interrupts on reads and sets the flag of the CPU it is on at that instant (percpu.h). */
static inline bool need_resched(void) { return percpu_read(need_resched) != 0; }
static inline void set_need_resched(bool on) { percpu_write(need_resched, (uint8_t)on); }

/**
 * Lays out a first-run switch frame just below frame_top so that switching to
 * the returned context "returns" into entry with the given RFLAGS.
 */
uint64_t *scheduler_make_context(void *frame_top, void (*entry)(void), uint64_t rflags);

/* switch.asm, isr_stubs.asm */
void simple_switch(uint64_t **save_rsp, uint64_t *new_rsp);
void ret_from_fork(void);

/** First instruction of every new task (switch.asm): finishes the switch that started it, then jumps to the entry in rbx. */
void task_start(void);

/** Second half of a context switch; see scheduler.c. */
void scheduler_finish_switch(void);

#ifdef COAL_RACECHECK
/** The race checker's preemption: what a clock event at the end of the slice does, in favour of any queued task. */
void scheduler_racecheck_preempt(void);
/** True if a preemption of the running task would let something else run: a task queued on this CPU, or another CPU. */
bool scheduler_racecheck_others(void);
#endif

#endif
