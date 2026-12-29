/**
 * EEVDF scheduler: Earliest Eligible Virtual Deadline First (Stoica & Abdel-Wahab, "Earliest
 * Eligible Virtual Deadline First", TR-95-22, 1995; the variant in Linux 6.6, Zijlstra 2023).
 *
 * Every runnable task has a weight (Linux nice table), a virtual runtime v (CPU time scaled by
 * 1024/weight) and a virtual deadline d = v + slice/weight. V is the weighted average of all v; a
 * task is eligible when v <= V, i.e. it has not received more than its fair share. The next task is
 * the eligible one with the earliest deadline. A task's lag V - v is kept while it sleeps, so
 * sleeping neither earns nor loses CPU share.
 *
 * Two red-black trees hold the queued tasks: `ready` (eligible, ordered by deadline) and `pending`
 * (not yet eligible, ordered by v). Picking moves tasks whose time has come from `pending` to
 * `ready`, then takes the leftmost of `ready`: O(log n). The running task is not in a tree but is
 * part of the sums, and keeps the CPU until its deadline passes (run to parity), which bounds the
 * number of context switches. Tasks that sleep after a short burst ask for a short slice, so their
 * deadlines come early and they are picked quickly after a wake-up.
 *
 * There is no periodic tick: the clock event device is armed for the end of the running task's
 * slice, and only while another task is waiting for the CPU.
 */
#define LOG_MODULE "sched"
#include <kernel/core/log.h>
#include <kernel/process/scheduler.h>
#include <kernel/process/process.h>
#include <kernel/process/rlimit.h>
#include <kernel/process/fpu.h>
#include <kernel/process/exec.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/msr.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/lib/div64.h>
#include <kernel/lib/string.h>
#include <kernel/lib/assert.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/paging.h>
#include <kernel/debug/lockdep.h>
#include <kernel/debug/schedlat.h>
#include <kernel/debug/racecheck.h>
#include <kernel/sync/bkl.h>
#include <kernel/cpu/ipi.h>
#include <kernel/drivers/timer/lapic.h>
#include <kernel/cpu/smp.h>
#include <kernel/fs/vfs/fs_errno.h>

#define IDLE_STACK_SIZE 4096
#define NICE_0_WEIGHT   1024
#ifdef COAL_RACECHECK
/* The race checker's kernel runs kernel code many times slower (a call before every memory access), and under -icount that is
 * guest time: with the usual slices a task switch alone costs about a slice, and the tasks do nothing but switch. Eight times
 * longer slices keep the work done per slice near that of the other kernels. */
#define SLICE_NORMAL_NS 24000000u
#define SLICE_SHORT_NS   6000000u
#else
#define SLICE_NORMAL_NS 3000000u    /* CPU-bound tasks */
#define SLICE_SHORT_NS   750000u    /* tasks that sleep after less than this; Linux 6.6's base slice */
#endif
#define LAG_FLOOR_NS    1000000u
#define REBASE_NS       (1u << 28)  /* keep the offsets small enough for 64-bit sums */

/* Linux kernel/sched/core.c, prio_to_weight: each nice step is about 10% CPU. */
static const uint32_t prio_to_weight[40] = {
    88761, 71755, 56483, 46273, 36291, 29154, 23254, 18705, 14949, 11916,
     9548,  7620,  6100,  4904,  3906,  3121,  2501,  1991,  1586,  1277,
     1024,   820,   655,   526,   423,   335,   272,   215,   172,   137,
      110,    87,    70,    56,    45,    36,    29,    23,    18,    15,
};

struct switch_frame {            /* mirrors simple_switch in switch.asm */
    uint64_t r15, r14, r13, r12, rbp, rbx;
    uint64_t rflags;
    uint64_t ret;
};


/* One run queue per CPU. `lock` protects the trees, the sums and the state of every task queued here; it is a raw lock (no
 * lock checker: the task that takes it is not the one that drops it, see schedule()). Taken with interrupts off. */
struct runq {
    volatile uint32_t lock;
    struct rb_tree ready, pending;
    uint32_t nr;                 /* tasks in the two trees */
    uint32_t load;               /* sum of the weights of all runnable tasks, the running one included */
    int64_t  lag_sum;            /* sum of weight * (v - origin) over the same tasks */
    uint64_t origin;             /* reference point for the offsets; moved when they grow */
    tgroup_t *charge_tg;         /* CPU time to charge to this group once the lock is dropped: charging can send a signal, which wakes tasks */
    uint64_t charge_ns;
    uint64_t busy_ns;            /* CPU time charged to tasks on this CPU (/proc/stat) */
    tcb_t   *prev;               /* the task that just switched away: still `on_cpu` until the next one calls finish_switch */
#ifdef COAL_DEBUG_KERNEL
    uint32_t owner;              /* CPU index + 1 that holds `lock` (0: free): an unlock by another CPU is a bug */
#endif
};

static struct runq g_rq[MAX_CPUS];
#define rq (g_rq[this_cpu()->id])

static void rq_lock(struct runq *q) {
    while (__atomic_test_and_set(&q->lock, __ATOMIC_ACQUIRE))
        while (__atomic_load_n(&q->lock, __ATOMIC_RELAXED)) asm volatile("pause" ::: "memory");
#ifdef COAL_DEBUG_KERNEL
    q->owner = this_cpu()->id + 1;
#endif
}

static void rq_unlock(struct runq *q) {
    tgroup_t *tg = q->charge_tg;
    uint64_t ns = q->charge_ns;

#ifdef COAL_DEBUG_KERNEL
    if (q->owner != this_cpu()->id + 1) {      /* the lock would stay held by nobody and the next user of the queue spins forever */
        LOG_ERROR("cpu %u unlocks run queue %u, held by cpu %d", (unsigned)this_cpu()->id, (unsigned)(q - g_rq), (int)q->owner - 1);
        KERNEL_PANIC_HALT("sched: run queue unlocked by a CPU that does not hold it");
    }
    q->owner = 0;
#endif
    q->charge_tg = NULL;
    q->charge_ns = 0;
    __atomic_clear(&q->lock, __ATOMIC_RELEASE);
    if (tg) rlimit_charge(tg, ns);          /* may send a signal and so take run queue locks */
}

static uintptr_t rq_lock_irqsave(struct runq *q) {
    uintptr_t flags = local_irq_save();

    rq_lock(q);
    return flags;
}

/* This CPU's run queue, locked. The CPU is read only once interrupts are off: with them on, a clock event can switch the task
 * out (scheduler_timer_event -> schedule) and it may resume on another CPU, which would then lock the first CPU's queue and
 * unlock its own, leaving the first one locked forever (seen: debug kernel, 4 CPUs, thr_torture's sched_yield; every CPU spun). */
static struct runq *this_rq_lock_irqsave(uintptr_t *flags) {
    struct runq *q;

    *flags = local_irq_save();
    q = &rq;
    rq_lock(q);
    return q;
}

static void rq_unlock_irqrestore(struct runq *q, uintptr_t flags) {
    rq_unlock(q);
    local_irq_restore(flags);
}

#define g_current cpu_current()           /* the task on this CPU (percpu.h) */
#ifdef COAL_RACECHECK
#define RACE_SWITCHING(on) percpu_write(rc_switching, (uint8_t)(on))
#else
#define RACE_SWITCHING(on) ((void)0)
#endif
static bool g_started;
static volatile uint32_t g_sched_mask;         /* CPUs that run the scheduler (bit per index) */

static pcb_t g_idle[MAX_CPUS];                 /* the idle task of each CPU (pid 0) */
#define IDLE (&g_idle[this_cpu()->id].task)
#define IS_IDLE(t) ((t)->process >= &g_idle[0] && (t)->process < &g_idle[MAX_CPUS])

/* The slot above the frame keeps the stack 16-byte aligned for `entry` (ret_from_fork skips it). */
uint64_t *scheduler_make_context(void *frame_top, void (*entry)(void), uint64_t rflags) {
    struct switch_frame *f = (struct switch_frame *)((char *)frame_top - 8) - 1;
    memset(f, 0, sizeof(*f));
    f->rflags = 0x2;                         /* interrupts stay off until task_start has dropped the run queue lock */
    f->r12 = rflags;                         /* ... and then it loads these */
    f->rbx = (uint64_t)entry;
    f->ret = (uint64_t)task_start;           /* finishes the switch that started the task, then jumps to `entry` */
    return (uint64_t *)f;
}

/* The second half of a context switch, run by the task that was switched to (on its own stack, with the run queue lock of
 * this CPU still held by the task that switched away): the previous task is off the CPU now, so it may be woken on another
 * CPU or have its stack freed. */
void scheduler_finish_switch(void) {
    struct runq *q = &rq;
    tcb_t *prev = q->prev, *self = g_current;

    q->prev = NULL;
    if (prev) __atomic_store_n(&prev->on_cpu, false, __ATOMIC_RELEASE);
    RACE_SWITCHING(0);
    rq_unlock(q);
    /* prev is off the CPU (a waker or a stealer may take it now): let the CPUs that wait for the big kernel lock in before this
     * task goes on, so that tasks switching back and forth inside the kernel do not keep them out. */
    bkl_relax();
#ifdef COAL_DEBUG_KERNEL
    if (self->bkl_depth != 1 || !bkl_held()) {
        LOG_WARN("sched: tid %u resumed with big kernel lock depth %u saved, held %d", (unsigned)self->process->pid,
                 (unsigned)self->bkl_depth, (int)bkl_held());
        KERNEL_PANIC_HALT("sched: big kernel lock depth not restored at a task switch");
    }
#endif
    self->bkl_depth = 0;
}

/* ---- virtual time ------------------------------------------------------------------- */

static int64_t offset(struct runq *q, const tcb_t *t) {
    return (int64_t)(t->vruntime - q->origin);
}

/* V, the weighted average of v. The quotient is the mean offset, which rebase(q) keeps far below 2^31,
 * so one IDIV does it; the remainder fixes the rounding toward zero into a floor. */
static uint64_t avg_vruntime(struct runq *q) {
    if (!q->load) return q->origin;
    return q->origin + (uint64_t)div64_s32_floor(q->lag_sum, q->load);
}

/* V as of now. The running task's time since its last charge is in none of the sums, and a task that runs alone is charged only when
 * something interrupts its CPU: seconds can be missing. A task placed at the V of the sums then started that far behind, and the running
 * one, charged a moment later, did not get the CPU back before the newcomer had caught up: it waited for as long as it had run alone.
 * Computed, not charged: a charge can send a signal (rq_unlock), and tasks are woken with other locks held. */
static uint64_t avg_vruntime_now(struct runq *q) {
    const tcb_t *cur = g_cpus[q - g_rq].current;
    int64_t ran;

    if (!q->load) return q->origin;
    if (!g_started || IS_IDLE(cur) || (ran = (int64_t)(clock_ns() - cur->exec_start)) <= 0) return avg_vruntime(q);
    return q->origin + (uint64_t)div64_s32_floor(q->lag_sum + ran * NICE_0_WEIGHT, q->load);       /* weight * to_virtual(ran) */
}

static bool eligible(struct runq *q, const tcb_t *t) {
    return q->lag_sum >= offset(q, t) * (int64_t)q->load;      /* v <= V without dividing */
}

/* Real time to virtual time: ns * 1024 / weight. */
static uint64_t to_virtual(uint64_t ns, const tcb_t *t) {
    return t->weight == NICE_0_WEIGHT ? ns : mul64_32_shr32(ns << 10, t->inv_weight);
}

static uint64_t slice_virtual(const tcb_t *t) {
    return to_virtual(t->slice_ns, t);
}

/* Real time the task can still run before its deadline. */
static uint64_t slice_left_ns(const tcb_t *t) {
    return t->deadline > t->vruntime ? ((t->deadline - t->vruntime) * t->weight) >> 10 : 0;
}

static void set_weight(tcb_t *t, int nice) {
    t->nice = (int8_t)(nice < NICE_MIN ? NICE_MIN : nice > NICE_MAX ? NICE_MAX : nice);
    t->weight = prio_to_weight[t->nice - NICE_MIN];
    t->inv_weight = (uint32_t)div64_32(1ull << 32, t->weight);
}

static void sums_add(struct runq *q, const tcb_t *t) {
    q->load += t->weight;
    q->lag_sum += (int64_t)t->weight * offset(q, t);
}

static void sums_sub(struct runq *q, const tcb_t *t) {
    q->load -= t->weight;
    q->lag_sum -= (int64_t)t->weight * offset(q, t);
}

static void rebase(struct runq *q) {
    uint64_t v = avg_vruntime(q);

    q->lag_sum -= (int64_t)(v - q->origin) * (int64_t)q->load;
    q->origin = v;
}

/* Charges the CPU time since the last call to t. True if its slice (virtual deadline) is used up;
 * it then gets a new deadline and loses its protection. */
static bool update_curr(struct runq *q, tcb_t *t, uint64_t now) {
    uint64_t delta, dv;

    if (IS_IDLE(t) || (int64_t)(now - t->exec_start) <= 0) return false;   /* `now` may predate a charge made by a wake-up */
    delta = now - t->exec_start;
    t->exec_start = now;
    t->process->cpu_ns += delta;
    q->busy_ns += delta;
    if (t->process->tg) { q->charge_tg = t->process->tg; q->charge_ns += delta; }   /* charged at unlock; a thread that is exiting has left its group */
    t->ran_ns = delta > 0xFFFFFFFFu - t->ran_ns ? 0xFFFFFFFFu : t->ran_ns + (uint32_t)delta;
    dv = to_virtual(delta, t);
    t->vruntime += dv;
    q->lag_sum += (int64_t)t->weight * (int64_t)dv;
    if (offset(q, t) > REBASE_NS) rebase(q);
    if (t->vruntime < t->deadline) return false;
    t->deadline = t->vruntime + slice_virtual(t);
    t->protect = false;
    return true;
}

/* ---- run queue ---------------------------------------------------------------------- */

static bool queued(struct runq *q) {
    return q->nr != 0;
}

static void tree_insert(struct runq *q, struct rb_tree *tree, tcb_t *t, bool by_deadline) {
    struct rb_node *parent = NULL, *n = tree->root;
    uint64_t key = by_deadline ? t->deadline : t->vruntime;
    bool left = true;

    while (n) {
        const tcb_t *c = rb_entry(n, tcb_t, rb);

        parent = n;
        left = (int64_t)(key - (by_deadline ? c->deadline : c->vruntime)) < 0;
        n = left ? n->left : n->right;
    }
    rb_tree_insert_at(tree, parent, &t->rb, left);
    q->nr++;
}

static void queue_add(struct runq *q, tcb_t *t) {
    if (eligible(q, t)) {
        t->queue = RQ_READY;
        tree_insert(q, &q->ready, t, true);
    } else {
        t->queue = RQ_PENDING;
        tree_insert(q, &q->pending, t, false);
    }
}

static void queue_del(struct runq *q, tcb_t *t) {
    rb_tree_remove(t->queue == RQ_READY ? &q->ready : &q->pending, &t->rb);
    t->queue = RQ_NONE;
    q->nr--;
}

static tcb_t *first(struct rb_tree *tree) {
    struct rb_node *n = rb_tree_first(tree);

    return n ? rb_entry(n, tcb_t, rb) : NULL;
}

/* The task to run next: the eligible one with the earliest deadline. `curr` is the running task if it
 * is still runnable (it is not in a tree). Returns NULL if nothing is runnable. */
static tcb_t *pick(struct runq *q, tcb_t *curr) {
    tcb_t *t;

    if (!curr && q->nr == 1) return first(q->ready.root ? &q->ready : &q->pending);   /* nothing to choose */
    if (curr && !eligible(q, curr)) curr = NULL;
    if (curr && curr->protect) return curr;
    while ((t = first(&q->pending)) && eligible(q, t)) {       /* their time has come */
        queue_del(q, t);
        t->queue = RQ_READY;
        tree_insert(q, &q->ready, t, true);
    }
    while ((t = first(&q->ready)) && !eligible(q, t)) {        /* V moved back since they were queued */
        queue_del(q, t);
        t->queue = RQ_PENDING;
        tree_insert(q, &q->pending, t, false);
    }
    t = first(&q->ready);
    if (curr && (!t || curr->deadline <= t->deadline)) return curr;
    return t ? t : first(&q->pending);
}

/* Puts a task that starts running or wakes up on the queue, at its remembered lag. */
static void place(struct runq *q, tcb_t *t, bool is_new) {
    uint64_t vslice = slice_virtual(t);

    t->vruntime = avg_vruntime_now(q) - (is_new ? 0 : (uint64_t)t->vlag);
    t->deadline = t->vruntime + (is_new ? vslice / 2 : vslice);
    t->ran_ns = 0;
    sums_add(q, t);
}

/* Takes a task that stops being runnable out of the sums; a sleeper keeps its lag behind v, the queue's V. */
static void unplace(struct runq *q, tcb_t *t, uint64_t v) {
    if (t->state != TASK_ZOMBIE) {
        int64_t lag = (int64_t)(v - t->vruntime);
        int64_t limit = (int64_t)to_virtual(2 * t->slice_ns > LAG_FLOOR_NS ? 2 * t->slice_ns : LAG_FLOOR_NS, t);

        t->vlag = lag < -limit ? -limit : lag > limit ? limit : lag;
        t->slice_ns = t->ran_ns < SLICE_SHORT_NS ? SLICE_SHORT_NS : SLICE_NORMAL_NS;
    }
    sums_sub(q, t);
}

/* ---- switching ---------------------------------------------------------------------- */

uint64_t g_switch_count;


#ifdef COAL_DEBUG_KERNEL
/* The run queue's counters against its trees (debug kernel): every runnable task of this CPU but the running one is in a tree, and nr, load and lag_sum
 * are the sums over the trees plus the running task (which is in the sums from its placement until schedule() unplaces it). A task counted in one
 * and not the other makes V, and with it eligibility, wrong: a task can then stay ineligible, or run too long. */
static void check_queue(struct runq *q, const tcb_t *cur, const char *where) {
    uint32_t n = 0, load = 0;
    int64_t sum = 0;

    for (int k = 0; k < 2; k++) {
        for (struct rb_node *x = rb_tree_first(k ? &q->pending : &q->ready); x; x = rb_node_next(x)) {
            const tcb_t *t = rb_entry(x, tcb_t, rb);

            n++;
            load += t->weight;
            sum += (int64_t)t->weight * offset(q, t);
            if (t->queue != (k ? RQ_PENDING : RQ_READY)) KERNEL_PANIC_HALT("sched: a task in a tree has the wrong queue mark");
        }
    }
    if (cur && !IS_IDLE(cur)) {
        load += cur->weight;
        sum += (int64_t)cur->weight * offset(q, cur);
    }
    if (n != q->nr || load != q->load || sum != q->lag_sum) {
        LOG_ERROR("run queue corrupt at %s: nr %u/%u load %u/%u lag_sum %ld/%ld (counters/trees+running), running tid %u state %d", where, q->nr, n,
                  q->load, load, (long)q->lag_sum, (long)sum, cur ? (unsigned)cur->process->pid : 0, cur ? (int)cur->state : -1);
        KERNEL_PANIC_HALT("sched: run queue sums do not match its trees");
    }
}
#define CHECK_QUEUE(q, cur, where) check_queue(q, cur, where)
#else
#define CHECK_QUEUE(q, cur, where) ((void)0)
#endif

void scheduler_log_state(void) {
    tcb_t *r = first(&rq.ready), *p = first(&rq.pending);
    uint32_t n = 0, load = 0;
    int64_t sum = 0;

    for (int k = 0; k < 2; k++) {                  /* the trees against the counters: a task in the sums but not queued is the one running */
        for (struct rb_node *x = rb_tree_first(k ? &rq.pending : &rq.ready); x; x = rb_node_next(x)) {
            tcb_t *t = rb_entry(x, tcb_t, rb);

            n++;
            load += t->weight;
            sum += (int64_t)t->weight * offset(&rq, t);
            LOG_WARN("sched:   in %s tree: tid %u state %d queue %d vruntime off %ld", k ? "pending" : "ready", (unsigned)t->process->pid, (int)t->state,
                     (int)t->queue, (long)offset(&rq, t));
        }
    }
    LOG_WARN("sched: queued %u load %u lag_sum %ld origin %lu, trees hold %u tasks load %u sum %ld (the running task is the difference), ready first %p (tid %u state %d), pending first %p (tid %u state %d)",
             rq.nr, rq.load, (long)rq.lag_sum, (unsigned long)rq.origin, n, load, (long)sum, (void *)r, r ? (unsigned)r->process->pid : 0,
             r ? (int)r->state : -1, (void *)p, p ? (unsigned)p->process->pid : 0, p ? (int)p->state : -1);
}

static void switch_to(tcb_t *prev, tcb_t *next) {
    g_switch_count++;
    static uint64_t *boot_context;           /* sink for the boot stack */
#ifdef COAL_DEBUG_KERNEL
    static struct lockdep_state boot_ld;
    lockdep_switch(prev ? &prev->ld : &boot_ld, &next->ld);
#endif
    pcb_t *np = next->process;

    cpu_set_current(next);
    if (np->pid) {                           /* the user FS and GS bases belong to the process */
        if (prev) cpu_get_user_bases(&prev->process->fs_base, &prev->process->gs_base);
        cpu_set_user_bases(np->fs_base, np->gs_base);
    }
    cpu_set_kernel_stack((uint64_t)np->kernel_stack_vaddr_top);
    fpu_task_switch(np);
    uint64_t cr3 = np->page_directory_phys ? (uint64_t)np->page_directory_phys : g_kernel_page_directory_phys;
    if (read_cr3() != cr3)               /* a task without an address space must not keep a dead one loaded */
        cpu_load_cr3(cr3);
    if (prev) { prev->on_cpu = true; rq.prev = prev; }
    next->on_cpu = true;
#ifdef COAL_DEBUG_KERNEL
    {   /* the frame about to be resumed must be one simple_switch or scheduler_make_context wrote: a return address in the kernel
         * and interrupts off (a stale TLB entry for the stack showed freed memory here) */
        const struct switch_frame *f = (const struct switch_frame *)next->context;
        extern char _kernel_text_start[], _kernel_text_end[];

        if (f->ret < (uint64_t)_kernel_text_start || f->ret >= (uint64_t)_kernel_text_end || (f->rflags & 0x200)) {
            LOG_ERROR("sched: cpu %u switches to tid %u with a bad frame at %p: ret %#lx rflags %#lx", (unsigned)this_cpu()->id,
                      (unsigned)next->process->pid, (const void *)f, (unsigned long)f->ret, (unsigned long)f->rflags);
            KERNEL_PANIC_HALT("sched: switch to a corrupt context frame");
        }
    }
#endif
    simple_switch(prev ? &prev->context : &boot_context, next->context);
    scheduler_finish_switch();              /* we are `prev` again, switched back in (by whichever CPU) */
}

/* CPU time the group can still use before its limit acts, as of `now`. update_curr() only notes the time it charged in the run
 * queue (rlimit_charge runs at the unlock: it can send a signal), so that time is still missing from the group's account here.
 * Without it the limit's clock event was armed late by the time since the group's last charge: a process that span alone on a
 * CPU got SIGXCPU up to a second late whenever some other timer fired on its CPU first (cpu_clock, 4 CPUs). */
static uint64_t cpu_limit_left_ns(const struct runq *q, const tgroup_t *tg) {
    uint64_t left = rlimit_cpu_left_ns(tg), pending = q->charge_tg == tg ? q->charge_ns : 0;

    return left > pending ? left - pending : 0;     /* 0: the charge at the unlock acts; the event that follows arms the next limit */
}

/* Makes `next` the running task: protects its slice and, if someone waits, arms the slice timer. */
static void start_running(struct runq *q, tcb_t *next, uint64_t now) {
    next->state = TASK_RUNNING;
    if (next == IDLE) return;
    next->protect = true;
    if (queued(q)) clockevent_request(now + slice_left_ns(next));
    if (next->process->tg && next->process->tg->cpu_next != RLIMIT_CPU_NEVER)
        clockevent_request(now + cpu_limit_left_ns(q, next->process->tg));
}



void schedule(void) {
    BKL_ASSERT("schedule");                              /* every switch happens with the big kernel lock held; released after it */
    lockdep_schedule();
    uintptr_t flags;
    struct runq *q = this_rq_lock_irqsave(&flags);  /* released by finish_switch, in whichever task runs next (on this CPU) */
    RACE_SWITCHING(1);
    tcb_t *prev = g_current, *next;
    uint64_t now = clock_ns();

    set_need_resched(false);
    if (prev != IDLE) update_curr(q, prev, now);
    if (prev == IDLE) {
        next = pick(q, NULL);
    } else if (prev->state == TASK_RUNNING) {
#ifdef COAL_RACECHECK
        bool forced = prev->rc_force;                /* the race checker preempts here: any queued task goes first */

        prev->rc_force = 0;
        next = queued(q) ? pick(q, forced ? NULL : prev) : prev;
#else
        next = queued(q) ? pick(q, prev) : prev;
#endif
        if (next != prev) {
            prev->state = TASK_READY;
            queue_add(q, prev);
        }
    } else {
        unplace(q, prev, avg_vruntime(q));             /* charged above */
        next = pick(q, NULL);
    }
    if (!next) next = IDLE;
    else if (next->queue != RQ_NONE) queue_del(q, next);
    if (next != prev && __atomic_load_n(&next->on_cpu, __ATOMIC_ACQUIRE))
        KERNEL_PANIC_HALT("sched: picked a task that is still on another CPU");

    start_running(q, next, now);
    CHECK_QUEUE(q, next, "schedule");
    if (next != prev) {
        next->exec_start = now;
#ifdef COAL_DEBUG_KERNEL
        if (prev->bkl_depth != 0) KERNEL_PANIC_HALT("sched: a running task has a big kernel lock depth saved");
#endif
        prev->bkl_depth = 1;                         /* given up after the switch, taken again before it runs on (finish_switch) */
        switch_to(prev, next);                       /* returns with the run queue lock released (finish_switch) */
        local_irq_restore(flags);
        return;
    }
    RACE_SWITCHING(0);
    rq_unlock(q);
    bkl_relax();                                     /* a schedule() that kept the task lets the waiting CPUs in too */
    local_irq_restore(flags);
}

#ifdef COAL_RACECHECK
void scheduler_racecheck_preempt(void) {
    g_current->rc_force = 1;
    schedule();
}

__attribute__((no_sanitize("thread"))) bool scheduler_racecheck_others(void) {     /* called by the checker itself */
    return g_ncpus > 1 || g_rq[percpu_read(id)].nr != 0;        /* one load each: a stale answer costs a sample, nothing else */
}
#endif

void yield(void) {
    tcb_t *t = g_current;

    if (g_started && !IS_IDLE(t)) {                /* go behind the others: give up the rest of the slice (no this_cpu(): interrupts are on) */
        uintptr_t flags;
        struct runq *q = this_rq_lock_irqsave(&flags);

        if (queued(q)) {
            t->deadline += slice_virtual(t);
            t->protect = false;
        }
        rq_unlock_irqrestore(q, flags);
    }
    schedule();
}

static bool steal_task(void);

static void idle_loop(void) {
    for (;;) {
        schedlat_sti();                         /* idle runs with interrupts on (raw sti below, or the switch that got here) */
        process_reap_orphans();
        if (frame_refill_zeroed()) {            /* idle time pays for the pool of zeroed frames */
            if (need_resched()) schedule();
            continue;
        }
        asm volatile("cli");
        if (!need_resched() && g_ncpus > 1 && steal_task()) set_need_resched(true);
        if (need_resched()) {
            asm volatile("sti");
            schedule();
        } else {
            bkl_unlock();                       /* nothing to do: an interrupt takes the lock again when it needs it */
            asm volatile("sti; hlt");
            asm volatile("cli");
            bkl_lock();
            asm volatile("sti");
            schedlat_sti();
        }
    }
}

void scheduler_init(void) {
    uint8_t *stack = kmalloc(IDLE_STACK_SIZE);

    if (!stack) KERNEL_PANIC_HALT("no memory for the idle stack");
    g_idle[0].task.process = &g_idle[0];
    g_idle[0].kernel_stack_vaddr_top = stack + IDLE_STACK_SIZE - 16;
    g_idle[0].task.context = scheduler_make_context(g_idle[0].kernel_stack_vaddr_top, idle_loop, 0x202);
    g_idle[0].task.state = TASK_READY;
    g_idle[0].task.bkl_depth = 1;            /* first run through task_start, like any new task */
    g_sched_mask = 1;
    for (int i = 0; i < MAX_CPUS; i++) g_rq[i].origin = 1ull << 62;   /* far from 0, so v - lag never wraps */
    racecheck_percpu_array(g_rq, sizeof(g_rq[0]), MAX_CPUS);
}

/* The first thing an application processor does once the boot CPU has said go: it becomes the CPU's idle task and runs the
 * idle loop, which takes tasks from its own run queue (and from other CPUs' wake-ups). Never returns. */
void scheduler_ap_enter(uint32_t idx, void *stack_top) {
    pcb_t *p = &g_idle[idx];
    uint32_t bit = 1u << idx;

    p->task.process = p;
    p->kernel_stack_vaddr_top = stack_top;
    p->task.state = TASK_RUNNING;
    p->task.cpu = (uint8_t)idx;
    p->task.on_cpu = true;
    cpu_set_current(&p->task);
    while (!__atomic_load_n(&g_smp_go, __ATOMIC_ACQUIRE)) asm volatile("pause");
    asm volatile("cli");
    bkl_lock();                              /* ticket mode now: the boot CPU holds ticket 0 until it first leaves the kernel */
    lapic_timer_local_init();
    __atomic_fetch_or(&g_ipi_mask, bit, __ATOMIC_ACQ_REL);
    write_cr3(read_cr3());                   /* anything cached before it counted as a target of a shootdown */
    __atomic_fetch_or(&g_sched_mask, bit, __ATOMIC_ACQ_REL);
    asm volatile("sti");
    idle_loop();
    __builtin_unreachable();
}

void scheduler_start(void) {
    tcb_t *next;
    uint64_t now = clock_ns();

    asm volatile("cli");                     /* the first task re-enables interrupts itself */
    rq_lock(&rq);                            /* dropped by the first task's finish_switch */
    next = pick(&rq, NULL);
    if (!next) next = IDLE;
    else queue_del(&rq, next);
    g_started = true;
#ifdef COAL_DEBUG_KERNEL
    g_schedlat_on = 1;                       /* per-CPU data and the clock work from here */
#endif
    next->exec_start = now;
    start_running(&rq, next, now);
    switch_to(NULL, next);
    __builtin_unreachable();
}

/* ---- wake-ups ----------------------------------------------------------------------- */

/* A task has become runnable: the running one keeps the CPU until its slice ends, so only make sure
 * the slice timer is armed (or, if the slice is already over, reschedule now). */
static void check_preempt(void) {
    tcb_t *cur = g_current;

    if (!g_started) return;
    if (IS_IDLE(cur) || (cur->state == TASK_RUNNING && !cur->protect)) {
        set_need_resched(true);
    } else if (cur->state == TASK_RUNNING) {
        clockevent_request(cur->exec_start + slice_left_ns(cur));
    }
}

/* The CPU for a task that becomes runnable: its last one if that is idle, else an idle one, else the least loaded. */
static unsigned select_cpu(const tcb_t *t) {
    unsigned best = t->cpu, best_load = ~0u;

    if (g_ncpus == 1) return 0;
    for (unsigned i = 0; i < MAX_CPUS; i++) {
        unsigned load;

        if (!(g_sched_mask & (1u << i))) continue;
        load = g_rq[i].nr + (IS_IDLE(g_cpus[i].current) ? 0 : 1);
        if (load < best_load || (load == best_load && i == t->cpu)) { best = i; best_load = load; }
    }
    return best;
}

/* Puts a runnable task on the queue of CPU t->cpu; the caller has chosen it. A remote CPU is told with an IPI. */
static void enqueue_task(tcb_t *t, bool is_new) {
    struct runq *q = &g_rq[t->cpu];
    uintptr_t flags = rq_lock_irqsave(q);

    if (t->queue != RQ_NONE) KERNEL_PANIC_HALT("sched: enqueue of a task that is already queued");
    if (!is_new && (t->state == TASK_READY || t->state == TASK_RUNNING)) KERNEL_PANIC_HALT("sched: enqueue of a task that is not asleep");
    place(q, t, is_new);
    t->state = TASK_READY;
    queue_add(q, t);
    bool here = t->cpu == this_cpu()->id;           /* read while interrupts are off: afterwards the caller may be moved */

    if (here) CHECK_QUEUE(q, g_current, "enqueue");
    rq_unlock_irqrestore(q, flags);
    if (here) {
        check_preempt();
        if (g_started && g_ncpus > 1 && q->nr && !IS_IDLE(g_current))            /* work is waiting here: wake an idle CPU to take it */
            for (unsigned i = 0; i < MAX_CPUS; i++)
                if (i != t->cpu && (g_sched_mask & (1u << i)) && IS_IDLE(g_cpus[i].current)) { ipi_resched(i); break; }
    }
    else if (g_started) ipi_resched(t->cpu);        /* it re-examines its queue (and arms its slice timer) on the way out */
}

/* Idle balancing: a CPU with nothing to run takes a waiting task from a CPU that is busy with another. The big kernel lock keeps
 * every other CPU out of the scheduler meanwhile, and a task in a tree is not on any CPU. */
static bool steal_task(void) {
    unsigned me = this_cpu()->id;

    for (unsigned i = 0; i < MAX_CPUS; i++) {
        struct runq *v = &g_rq[i];
        tcb_t *t;
        uintptr_t flags;

        if (i == me || !(g_sched_mask & (1u << i)) || !v->nr || IS_IDLE(g_cpus[i].current)) continue;
        flags = rq_lock_irqsave(v);
        t = first(&v->ready);
        if (!t) t = first(&v->pending);
        if (t && !t->on_cpu) {
            queue_del(v, t);
            unplace(v, t, avg_vruntime_now(v));
        } else {
            t = NULL;
        }
        rq_unlock_irqrestore(v, flags);
        if (t) {
            t->cpu = (uint8_t)me;
            t->state = TASK_BLOCKED;                 /* in transit: enqueue_task makes it ready again */
            enqueue_task(t, false);
            return true;
        }
    }
    return false;
}

static void make_runnable(tcb_t *t) {
    if (t == g_current) {                    /* still on the CPU, only about to block: cancel that */
        t->state = TASK_RUNNING;
        return;
    }
    t->cpu = (uint8_t)select_cpu(t);
    enqueue_task(t, false);
}

static void sleep_expired(struct ktimer *timer) {
    tcb_t *t = container_of(timer, tcb_t, sleep_timer);

    if (t->state == TASK_SLEEPING) make_runnable(t);
}

int scheduler_add_task(pcb_t *proc) {
    tcb_t *t = &proc->task;
    uintptr_t flags = local_irq_save();

    set_weight(t, t->nice);
    t->slice_ns = SLICE_NORMAL_NS;
    t->sleep_timer.fn = sleep_expired;
    t->bkl_depth = 1;                        /* starts in task_start -> finish_switch, which takes it over */
    t->cpu = (uint8_t)select_cpu(t);
    enqueue_task(t, true);
    local_irq_restore(flags);
    return 0;
}

void scheduler_unblock_task(tcb_t *task) {
    uintptr_t flags = local_irq_save();

    if (task->state == TASK_BLOCKED) make_runnable(task);
    local_irq_restore(flags);
}

void scheduler_wake(tcb_t *task) {
    uintptr_t flags;

    if (task->state == TASK_SLEEPING) timer_del(&task->sleep_timer);     /* before the run queue lock: timer callbacks take it */
    flags = local_irq_save();
    if (task->state == TASK_SLEEPING || task->state == TASK_BLOCKED) make_runnable(task);
    local_irq_restore(flags);
}

void sleep_ms(uint32_t ms) {
    if (ms == 0) { yield(); return; }

    uintptr_t flags = local_irq_save();
    tcb_t *t = g_current;

    timer_add(&t->sleep_timer, ms);
    t->state = TASK_SLEEPING;
    schedule();
    local_irq_restore(flags);
}

void scheduler_exit_current(void) {
    asm volatile("cli");
    g_current->state = TASK_ZOMBIE;
    schedule();
    __builtin_unreachable();
}

void scheduler_timer_event(uint64_t now) {
    tcb_t *cur = g_current;

    if (!g_started) return;
    rq_lock(&rq);                            /* interrupts are off in a clock event */
    if (cur != IDLE) {
        bool used_up = update_curr(&rq, cur, now);

        if (used_up && queued(&rq)) set_need_resched(true);
        else if (queued(&rq)) clockevent_request(now + slice_left_ns(cur));
        /* The event that fired may have been the slice end: arm the next CPU limit again. */
        if (cur->process->tg && cur->process->tg->cpu_next != RLIMIT_CPU_NEVER)
            clockevent_request(now + cpu_limit_left_ns(&rq, cur->process->tg));
    }
    rq_unlock(&rq);
    if (need_resched()) schedule();
}

/* The running task's CPU time is charged at scheduling events only, so a thread that runs undisturbed on its CPU (nothing else queued: no slice
 * timer) has the time of its current run missing when it reads its own CPU clock. Brings the accounting up to now. */
/* The running task's time since its last charge is added, not charged (see avg_vruntime_now): a task alone on its CPU can go
 * uncharged for seconds. Both numbers come from one reading of the clock, so neither busy nor idle time ever goes back. */
uint64_t scheduler_cpu_busy_ns(uint32_t cpu, uint64_t *now) {
    struct runq *q = &g_rq[cpu];
    uintptr_t flags = rq_lock_irqsave(q);
    const tcb_t *cur = g_cpus[cpu].current;
    uint64_t busy = q->busy_ns;

    *now = clock_ns();
    if (cur && !IS_IDLE(cur) && (int64_t)(*now - cur->exec_start) > 0) busy += *now - cur->exec_start;
    rq_unlock_irqrestore(q, flags);
    return busy;
}

uint32_t scheduler_nr_running(void) {
    uint32_t n = 0;

    for (uint32_t c = 0; c < g_ncpus; c++) {
        uintptr_t flags = rq_lock_irqsave(&g_rq[c]);
        const tcb_t *cur = g_cpus[c].current;
        n += g_rq[c].nr + (cur && !IS_IDLE(cur) ? 1 : 0);
        rq_unlock_irqrestore(&g_rq[c], flags);
    }
    return n;
}

void scheduler_charge_current(void) {
    uintptr_t flags;
    tcb_t *cur = g_current;

    if (!g_started || IS_IDLE(cur)) return;         /* not `== IDLE`: that reads this CPU's number, and interrupts are on */
    struct runq *q = this_rq_lock_irqsave(&flags);

    if (update_curr(q, cur, clock_ns()) && queued(q)) set_need_resched(true);
    rq_unlock_irqrestore(q, flags);
}

void scheduler_set_nice(tcb_t *t, int nice) {
    uintptr_t flags = local_irq_save();
    struct runq *q = t == g_current ? &rq : &g_rq[t->cpu];   /* the queue the task is on (the big kernel lock keeps t->cpu still) */
    uint32_t old = t->weight;

    rq_lock(q);
    bool runnable = t->state == TASK_READY || t->state == TASK_RUNNING;

    if (runnable && t != IDLE) {
        bool was_queued = t->queue != RQ_NONE;
        uint64_t left;

        if (t == g_current) update_curr(q, t, clock_ns());      /* charge the time so far at the old weight */
        left = t->deadline - t->vruntime;                    /* the unused slice keeps its real length */
        if (was_queued) queue_del(q, t);
        sums_sub(q, t);
        set_weight(t, nice);
        sums_add(q, t);
        t->deadline = t->vruntime + div64_32(left * old, t->weight);
        if (was_queued) queue_add(q, t);
    } else {
        set_weight(t, nice);
        t->vlag = div64_s32_floor(t->vlag * (int64_t)old, t->weight);   /* the same real lag */
    }
    rq_unlock_irqrestore(q, flags);
}

tcb_t *get_current_task(void) {
    return g_current;
}

bool scheduler_is_ready(void) {
    return g_started;
}

/* ---- test hook: an in-kernel wake ping-pong (test bkl_pingpong) ---------------------- */

/* Two tasks that wake each other inside the kernel never reach a return to user mode. Each wake puts the peer on the waker's
 * CPU, so after the first round both run on one CPU, switching back and forth; every other CPU must still get into the kernel. */
static struct {
    tcb_t   *t[2];
    unsigned n, left, turn;
    bool     done;
    uint64_t end;
} g_pp;

static void pp_wake_here(tcb_t *t) {
    if (t->state != TASK_BLOCKED) return;
    if (t == g_current) { t->state = TASK_RUNNING; return; }
    t->cpu = (uint8_t)this_cpu()->id;
    enqueue_task(t, false);
}

volatile uint64_t g_pp_rounds;

long scheduler_pingpong_test(uint32_t ms) {
    uintptr_t flags = local_irq_save();
    tcb_t *self = g_current;
    long rounds = 0;
    unsigned me;

    if (g_pp.n >= 2) { local_irq_restore(flags); return -EBUSY; }
    me = g_pp.n++;
    g_pp.t[me] = self;
    if (me == 0) {
        g_pp.turn = 1;                          /* the first caller waits for the second */
        g_pp.done = false;
    } else {
        g_pp.end = clock_ns() + (uint64_t)(ms > 10000 ? 10000 : ms) * 1000000ull;
        g_pp.left = 2;
        g_bkl_wait_rounds_max = 0;              /* /proc/bklstat pingpong_wait_rounds: this ping-pong's */
    }
    for (;;) {
        while (g_pp.turn != me && !g_pp.done) {
            self->state = TASK_BLOCKED;
            schedule();
        }
        if (g_pp.done) break;
        rounds++;
        __atomic_fetch_add(&g_pp_rounds, 1, __ATOMIC_RELEASE);
        if (clock_ns() >= g_pp.end) g_pp.done = true;
        g_pp.turn = 1 - me;
        pp_wake_here(g_pp.t[1 - me]);
    }
    if (--g_pp.left == 0) g_pp.n = 0;           /* both are out: the hook is free again */
    local_irq_restore(flags);
    return rounds;
}

/* ---- test hook: per-CPU reads of a task that changes CPU inside the kernel (test sched_migrate) ---- */

long scheduler_cpucheck_test(uint32_t ms) {
    uint64_t end = clock_ns() + (uint64_t)(ms > 1000 ? 1000 : ms) * 1000000ull;
    tcb_t *self = g_current;
    long moves = 0, bad = 0;
    uint32_t last = MAX_CPUS, round = 0;

    /* Interrupts are on: a clock event may switch the caller out at any instruction of the loop, and yield() does so whenever
     * another task waits; an idle CPU then takes the caller over. Every fourth round it sleeps a millisecond instead: its CPU
     * may fall idle and take a waiting caller from another CPU, and the wake-up puts it on the CPU that suits then. Nothing read
     * before a switch may be used for "this CPU" after it. */
    do {
        for (unsigned i = 0; i < 64; i++) {
            if (!bkl_held()) bad |= SCHED_CPUCHECK_BKL;         /* a task in the kernel holds the lock wherever it runs */
            uintptr_t flags = local_irq_save();
            struct percpu *cpu = this_cpu();

            if (cpu->self != cpu || cpu->current != self || !cpu->bkl_held) bad |= SCHED_CPUCHECK_PTR;
            if (cpu->id != last) {
                if (last != MAX_CPUS && moves < SCHED_CPUCHECK_MOVES) moves++;
                last = cpu->id;
            }
            local_irq_restore(flags);
        }
        if (++round % 4) yield();
        else sleep_ms(1);
    } while (clock_ns() < end);
    return moves | bad;
}
