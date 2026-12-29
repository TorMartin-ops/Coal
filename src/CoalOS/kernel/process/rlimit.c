/**
 * @file rlimit.c
 * @brief Resource limits: CPU time, address space size, process count (see rlimit.h).
 */
#include <kernel/process/rlimit.h>
#include <kernel/sync/spinlock.h>
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/memory/mm.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include <kernel/lib/div64.h>
#include <kernel/drivers/timer/timer.h>
#include <kernel/drivers/timer/pit.h>

#define NEVER      RLIMIT_CPU_NEVER

static int slot(uint32_t resource) {
    switch (resource) {
    case RLIMIT_CPU:   return RL_CPU;
    case RLIMIT_NPROC: return RL_NPROC;
    case RLIMIT_AS:    return RL_AS;
    case RLIMIT_FSIZE: return RL_FSIZE;
    case RLIMIT_NOFILE: return RL_NOFILE;
    case RLIMIT_STACK: return RL_STACK;
    case RLIMIT_NICE:  return RL_NICE;
    case RLIMIT_CORE:  return RL_CORE;                  /* stored only, from here on (rlimit.h) */
    case RLIMIT_MEMLOCK: return RL_MEMLOCK;
    case RLIMIT_LOCKS: return RL_LOCKS;
    case RLIMIT_SIGPENDING: return RL_SIGPENDING;
    case RLIMIT_MSGQUEUE: return RL_MSGQUEUE;
    case RLIMIT_RTPRIO: return RL_RTPRIO;
    case RLIMIT_RTTIME: return RL_RTTIME;
    default:           return -1;
    }
}

static uint32_t limit_ms(uint64_t seconds) {
    return seconds == RLIM_INFINITY || seconds > NEVER / 1000 ? NEVER : seconds * 1000;
}

/* CPU milliseconds at which rlimit_charge() has to act next: the soft limit, then the hard limit. */
static uint32_t cpu_deadline(const tgroup_t *p, uint32_t used_ms) {
    uint32_t soft = limit_ms(p->rlim[RL_CPU].cur), hard = limit_ms(p->rlim[RL_CPU].max);
    return used_ms < soft ? soft : hard;
}

void rlimit_init(tgroup_t *p) {
    for (int i = 0; i < RL_COUNT; i++) p->rlim[i] = (struct rlim){ RLIM_INFINITY, RLIM_INFINITY };
    p->rlim[RL_NOFILE] = (struct rlim){ 1024, 4096 };
    p->rlim[RL_NICE] = p->rlim[RL_RTPRIO] = (struct rlim){ 0, 0 };          /* Linux defaults */
    p->cpu_ms = p->cpu_ns_rem = 0;
    p->cpu_next = NEVER;
}

void rlimit_fork(tgroup_t *child, const tgroup_t *parent) {
    memcpy(child->rlim, parent->rlim, sizeof(child->rlim));
    child->cpu_ms = child->cpu_ns_rem = 0;
    child->cpu_next = cpu_deadline(child, 0);
}

int rlimit_set(tgroup_t *p, uint32_t resource, uint64_t cur, uint64_t max) {
    int i = slot(resource);
    if (resource >= RLIMIT_NLIMITS) return -EINVAL;
    if (i < 0) return cur == RLIM_INFINITY && max == RLIM_INFINITY ? 0 : -EINVAL;       /* not enforced: refused, not faked */
    if (cur > max) return -EINVAL;
    if (max > p->rlim[i].max) return -EPERM;           /* no privileges: limits only go down */
    p->rlim[i] = (struct rlim){ cur, max };
    if (i == RL_CPU) {
        p->cpu_next = cpu_deadline(p, p->cpu_ms);
        if (p->cpu_next != NEVER) clockevent_request(clock_ns() + rlimit_cpu_left_ns(p));
    }
    return 0;
}

int rlimit_get(const tgroup_t *p, uint32_t resource, uint64_t *cur, uint64_t *max) {
    if (resource >= RLIMIT_NLIMITS) return -EINVAL;
    int i = slot(resource);
    *cur = i < 0 ? RLIM_INFINITY : p->rlim[i].cur;
    *max = i < 0 ? RLIM_INFINITY : p->rlim[i].max;
    return 0;
}

/* Charges delta_ns of CPU time to p and acts when a limit is reached. */
void rlimit_charge(tgroup_t *p, uint64_t delta_ns) {
    uint64_t total = p->cpu_ns_rem + delta_ns;

    p->cpu_ms += (uint32_t)div64_32(total, 1000000);
    p->cpu_ns_rem = (uint32_t)(total - div64_32(total, 1000000) * 1000000);
    if (p->cpu_ms < p->cpu_next) return;
    uint32_t hard = limit_ms(p->rlim[RL_CPU].max);
    p->rl_hits |= RL_HIT(RL_CPU);
    if (p->cpu_ms >= hard) {
        signal_send_group(p, SIGKILL);
        p->cpu_next = NEVER;
    } else {
        signal_send_group(p, SIGXCPU);                     /* repeats every second until the hard limit */
        p->cpu_next = p->cpu_ms + 1000 < hard ? p->cpu_ms + 1000 : hard;
    }
}

/* The CPU time charged to the group so far. Its two parts change together in rlimit_charge(), which runs with interrupts off at
 * every clock event and task switch; read with interrupts on, an event between the two loads gave the milliseconds of before
 * and the remainder of after, and when the remainder had wrapped meanwhile the process CPU clock went backwards by up to a
 * millisecond (clock_gettime(CLOCK_PROCESS_CPUTIME_ID), getrusage). */
uint64_t rlimit_cpu_ns(const tgroup_t *p) {
    uintptr_t flags = local_irq_save();
    uint64_t ns = (uint64_t)p->cpu_ms * 1000000ull + p->cpu_ns_rem;

    local_irq_restore(flags);
    return ns;
}

/* Time the process can still run before rlimit_charge() has to act. */
uint64_t rlimit_cpu_left_ns(const tgroup_t *p) {
    uint64_t left = p->cpu_next > p->cpu_ms ? (uint64_t)(p->cpu_next - p->cpu_ms) * 1000000 : 0;

    return left > p->cpu_ns_rem ? left - p->cpu_ns_rem : 0;
}

void rlimit_exit(tgroup_t *p) {
    if (p->parent) p->parent->rl_hits |= p->rl_hits;
}

bool rlimit_fork_allowed(pcb_t *parent) {
    tgroup_t *tg = parent->tg;
    uint64_t limit = tg->rlim[RL_NPROC].cur;
    if (limit == RLIM_INFINITY) return true;
    uint32_t n = 0;
    uintptr_t flags = tasklist_lock();
    for (pcb_t *p = process_all(); p; p = p->all_next)
        if (p->pid) n++;
    tasklist_unlock(flags);
    if (n < limit) return true;
    tg->rl_hits |= RL_HIT(RL_NPROC);
    return false;
}

bool rlimit_vm_allowed(pcb_t *p, size_t grow) {
    uint64_t limit = p->tg->rlim[RL_AS].cur;
    if (limit == RLIM_INFINITY || !p->mm) return true;
    size_t total = mm_total_vm(p->mm);
    if (total <= limit && grow <= limit - total) return true;
    p->tg->rl_hits |= RL_HIT(RL_AS);
    return false;
}

size_t rlimit_hits_text(uint32_t mask, char *out, size_t size) {
    static const char *const names[RL_COUNT] = { "cpu", "nproc", "as", "fsize", "nofile" };
    size_t n = 0;
    for (int i = 0; i < RL_COUNT; i++) {
        if (!(mask & RL_HIT(i))) continue;
        size_t len = strlen(names[i]);
        if (n + len + 2 > size) break;
        if (n) out[n++] = ',';
        memcpy(out + n, names[i], len);
        n += len;
    }
    if (!n && size > 4) { memcpy(out, "none", 4); n = 4; }
    if (n < size) out[n] = 0;
    return n;
}
