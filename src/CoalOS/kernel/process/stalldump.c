/**
 * @file stalldump.c
 * @brief State of every task for a hung or stalled guest: stall_dump() and the stall watchdog.
 *
 * stall_dump() prints, per thread, the state, the wait queue or mutex it sleeps on (with the mutex owner), the
 * spinlocks it holds (debug kernel), signals, the user and kernel instruction pointers and a kernel backtrace. It is
 * called by the NMI handler (QEMU `inject-nmi`, which the test kit sends when a guest stops answering), by the
 * watchdog below, and by the panic path of the debug kernel. The watchdog runs when the command line has
 * `coal.stall=SECONDS` (the debug kernel defaults to 60): if no task switch happened for that long while a thread
 * exists that is not blocked forever by design, the dump is printed once per period.
 */
#define LOG_MODULE "stall"

#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/cpu/isr_frame.h>
#include <kernel/debug/ksan.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/process/process.h>
#include <kernel/process/futex.h>
#include <kernel/process/stalldump.h>
#include <kernel/sync/mutex.h>

static const char *state_name(task_state_t s) {
    switch (s) {
    case TASK_READY: return "ready";
    case TASK_RUNNING: return "running";
    case TASK_BLOCKED: return "blocked";
    case TASK_SLEEPING: return "sleeping";
    case TASK_ZOMBIE: return "zombie";
    }
    return "?";
}

static void print_ip(const char *what, uintptr_t ip) {
#ifdef COAL_DEBUG_KERNEL
    uintptr_t off, size;
    const char *name = ksym_lookup(ip, &off, &size);

    if (name) { LOG_WARN("    %s %#lx %s+%#lx", what, (unsigned long)ip, name, (unsigned long)off); return; }
#endif
    LOG_WARN("    %s %#lx", what, (unsigned long)ip);
}

static void dump_task(pcb_t *p, const struct isr_frame *cur_frame) {
    tcb_t *t = &p->task;
    bool is_cur = t == get_current_task();

    LOG_WARN("  tid %u tgid %u '%s' %s%s nice %d vruntime %lu deadline %lu queue %d ran_ns %u", (unsigned)p->pid, p->tg ? (unsigned)p->tg->tgid : 0,
             p->name, state_name(t->state), is_cur ? " (current)" : "", t->nice, (unsigned long)t->vruntime, (unsigned long)t->deadline, (int)t->queue, (unsigned)t->ran_ns);
    if (t->state == TASK_SLEEPING) LOG_WARN("    sleep timer %s, expires at wheel time %u (now %lu ms)",
                                              t->sleep_timer.pprev ? "armed" : "not armed", (unsigned)t->sleep_timer.expires,
                                              (unsigned long)(clock_ns() / 1000000ull));
    if (t->wait_q) LOG_WARN("    waits on queue %p", (void *)t->wait_q);
    if (t->wait_mutex) {
        mutex_t *m = t->wait_mutex;
        LOG_WARN("    waits for mutex %p owned by tid %u", (void *)m, m->owner ? (unsigned)m->owner->process->pid : 0);
    }
    if (p->mm && p->kernel_stack_vaddr_top && !p->exiting) {
        const isr_frame_t *u = user_regs_of(p);

        LOG_WARN("    user rip %#lx rsp %#lx rdi %#lx rsi %#lx rdx %#lx", (unsigned long)u->rip, (unsigned long)u->rsp, (unsigned long)u->rdi,
                 (unsigned long)u->rsi, (unsigned long)u->rdx);
    }
    LOG_WARN("    signals pending %#lx shared %#lx blocked %#lx%s", (unsigned long)p->pending_signals,
             p->tg ? (unsigned long)p->tg->shared_pending : 0ul, (unsigned long)p->sig_blocked, p->exiting ? " exiting" : "");
#ifdef COAL_DEBUG_KERNEL
    if (!is_cur) {
        for (unsigned i = 0; i < t->ld.nheld; i++)
            LOG_WARN("    holds spinlock %p taken at %#lx", t->ld.held[i].lock, (unsigned long)t->ld.held[i].ip);
    }
#endif
    if (is_cur && cur_frame) {
        print_ip("interrupted at rip", cur_frame->rip);
#ifdef COAL_DEBUG_KERNEL
        ksan_backtrace_frame(cur_frame);
#endif
    } else if (t->context && t->state != TASK_ZOMBIE) {      /* switch.asm: r15 r14 r13 r12 rbp rbx rflags, then the return address */
        uint64_t *c = t->context;

        print_ip("kernel rip", c[7]);
#ifdef COAL_DEBUG_KERNEL
        ksan_backtrace_task(c[7], c[4]);
#endif
    }
}

void stall_dump(const char *why, const struct isr_frame *frame) {
    unsigned n = 0;
    uintptr_t irq = local_irq_save();    /* a clock event must not switch tasks in the middle: the next task could exit, be freed or
                                          * move in a run queue while this walks the lists (requested dumps crashed on freed memory) */

    LOG_WARN("STALL DUMP (%s): up %lu ms, %lu task switches", why, (unsigned long)(clock_ns() / 1000000ull), (unsigned long)g_switch_count);
    scheduler_log_state();
    for (pcb_t *p = process_all(); p; p = p->all_next, n++)
        dump_task(p, frame);
    futex_dump();
    LOG_WARN("STALL DUMP end: %u threads", n);
    local_irq_restore(irq);
}

/* ---- watchdog ---------------------------------------------------------------------------------------------------- */

static struct ktimer wd_timer;
static uint64_t wd_seen_switches, wd_quiet_ms;
static uint32_t wd_limit_ms;
#define WD_TICK_MS 5000

static void wd_fire(struct ktimer *t) {
    if (g_switch_count != wd_seen_switches) {
        wd_seen_switches = g_switch_count;
        wd_quiet_ms = 0;
    } else {
        wd_quiet_ms += WD_TICK_MS;
        if (wd_quiet_ms >= wd_limit_ms) {
            stall_dump("no task switch", NULL);
            wd_quiet_ms = 0;
        }
    }
    timer_add(t, WD_TICK_MS);
}

void stall_watchdog_init(void) {
    char v[16];
    uint64_t secs = 0;
#ifdef COAL_DEBUG_KERNEL
    secs = 60;
#endif
    if (cmdline_get("coal.stall", 0, v, sizeof v)) {
        const char *e;
        if (!cmdline_number(v, &e, &secs)) secs = 0;
    }
    if (!secs) return;
    wd_limit_ms = (uint32_t)secs * 1000;
    wd_timer.fn = wd_fire;
    timer_add(&wd_timer, WD_TICK_MS);
}

#ifdef COAL_DEBUG_KERNEL
/* ---- deliberate deadlock for the self-test (debug kernel only) ------------------------------------------------------ */

static mutex_t st_lock[2];

/* Thread 0 takes lock 0 then lock 1, thread 1 takes lock 1 then lock 0: both sleep for good, each owning what the other
 * waits for. stall_selftest_release() lets them through again so that the test process can exit. */
void stall_selftest_deadlock(int which) {
    mutex_t *first = &st_lock[which & 1], *second = &st_lock[(which & 1) ^ 1];
    tcb_t *me = get_current_task();

    mutex_lock(first);
    sleep_ms(200);                                  /* the other thread has its first lock by now */
    mutex_lock(second);
    mutex_unlock(second);
    if (first->owner == me)
        mutex_unlock(first);
}

void stall_selftest_release(void) {
    mutex_unlock(&st_lock[0]);                      /* whoever waits for lock 0 proceeds; the chain unwinds */
}
#endif
