/**
 * @file racecheck.c
 * @brief Preemption race checker (see racecheck.h). Compiled without instrumentation, like the rest of kernel/debug.
 *
 * Everything here runs with the big kernel lock held (an access made without it, in the lock itself, an IPI or the NMI dump, is
 * ignored), and changes the checker's tables only with interrupts off: so the tables need no lock of their own.
 */
#define LOG_MODULE "race"

#include <kernel/debug/racecheck.h>

#ifdef COAL_RACECHECK
#include <kernel/debug/ksan.h>
#include <kernel/debug/lockdep.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/ipi.h>
#include <kernel/lib/string.h>
#include <kernel/process/process.h>
#include <kernel/process/scheduler.h>
#include <kernel/sync/bkl.h>

#define RC_WRITE    1u
#define RC_VOLATILE 2u
#define RC_RANGE    4u

#define RC_WATCHES   32
#define RC_SITE_BITS 16
#define RC_GLOB_BITS 17
#define RC_SEEN      16384
#define RC_SHARE_BITS 20
#define RC_DIRECT_BASE 0xffff800000000000ul     /* the direct map: slab objects and page frames */
#define RC_DIRECT_SPAN (1ul << 36)
#define RC_PENDING   32
#define RC_ARRAYS    8
#define RC_BT        6

extern char _kernel_text_start[], _kernel_data_start[], _kernel_data_end[];

enum { K_PREEMPT, K_IRQ, K_CHANGED, K_GLOBAL, K_PERCPU, K_STATE, K_SHARED, K_NOLOCK, K_KINDS };
static const char *const kind_text[K_KINDS] = { "preempt", "interrupt", "changed", "irq-data", "percpu", "state", "shared", "nolock" };

struct watch {
    tcb_t *task;                    /* the preempted task, NULL: free slot */
    uintptr_t addr, pc;
    uint32_t size, kind;
    uint64_t old;
    bool hit, hit_irq;
    uintptr_t hit_pc, hit_addr;
    uint32_t hit_size, hit_kind, hit_tid;
    uintptr_t hit_bt[RC_BT];
};

struct site { uint32_t pc, skip, samples, runs, boost; };               /* pc: offset in .text, 0: free */
#define RC_BOOST 8
struct glob { uint32_t gran; uint8_t flags, reported; uint32_t pc[4]; }; /* gran: 8-byte unit of .data/.bss + 1, 0: free */
enum { G_IRQ_R = 1, G_IRQ_W = 2, G_TASK_R = 4, G_TASK_W = 8 };

/* One 8-byte unit of the heap or of kernel data: who touched it last, and the last access made by a task that could be
 * preempted and held no mutex. `changes` counts how often the unit went from one context to another (it saturates): memory that
 * one task sets up and hands to another changes hands once, memory in shared use again and again. */
struct share {
    uint32_t key_lo;                /* unit number + 1, low bits; 0: free */
    uint8_t key_hi;
    uint8_t last_kind : 2, open_kind : 2, changes : 2, has_open : 1, reported : 1;
    uint8_t last_mask, open_mask;   /* which of the unit's 8 bytes: two fields that share a unit are not one */
    uint16_t last_ctx, open_ctx;
    uint32_t last_pc, open_pc;
} __attribute__((packed));
#define CTX_IRQ  0xFFFFu
#define CTX_IDLE 0xFF00u

struct report {
    uint8_t kind;
    uintptr_t a_pc, b_pc, addr;
    uint32_t a_tid, b_tid, a_size, b_size, a_kind, b_kind;
    uint64_t old, now;
    uintptr_t bt[RC_BT];
    bool have_bt;
};

volatile int g_rc_on;
static bool g_rc_panic, g_rc_disabled;
static volatile int g_rc_reporting;
static volatile unsigned g_nwatch;
static struct watch g_watch[RC_WATCHES];
static struct site g_site[1u << RC_SITE_BITS];
static struct glob g_glob[1u << RC_GLOB_BITS];
static struct { uint32_t a, b; uint8_t kind; uint32_t count; } g_seen[RC_SEEN];
static struct share g_share[1u << RC_SHARE_BITS];
static uint8_t g_page_units[1u << 16];  /* units recorded per page (hashed, saturating): a page with none is not searched when it is reused */
static struct report g_pending[RC_PENDING];
static volatile unsigned g_npending;
static struct { uintptr_t base; size_t elem; unsigned n; } g_arrays[RC_ARRAYS];
static unsigned g_narrays;
static uint64_t g_rng = 0x9e3779b97f4a7c15ull, g_seed;
static uint32_t g_max_shift = 10;       /* a site that has been sampled often is sampled once in up to 2 << this runs */
static struct {
    uint64_t accesses, preemptible, samples, switched, conflicts, noslot, reports, unique, dropped, sites, globals;
    uint64_t units, units_full, shared;
} g_stat;

/* One sample of a CPU that runs without the big kernel lock: the bytes it is about to use, held still for a moment while the other CPUs
 * go on. An access of theirs claims the slot (W_ARMED -> W_CLAIMED), so that the owner cannot reuse it, fills in the other side
 * and marks it W_HIT. The report waits in the slot (W_REPORT) for a task that may print. */
enum { W_IDLE, W_ARMED, W_CLAIMED, W_HIT, W_REPORT };
static struct nolock_watch { volatile uint32_t state; uint32_t size, kind, runs; uintptr_t addr; struct report r; } g_nolock[MAX_CPUS];
static volatile uint32_t g_nolock_armed, g_nolock_reports;
static uint64_t g_nolock_accesses, g_nolock_samples;     /* RACE-STAT, counted loosely */
static volatile uint8_t g_watch_guard;   /* a CPU without the big kernel lock that marks one of g_watch, against the end of that watch */
#define NOLOCK_EVERY 48u                 /* one access in so many is held still ... */
#define NOLOCK_SPINS 1500u               /* ... for so long */

static inline uintptr_t irq_off(void) {
    uintptr_t f;
    asm volatile("pushfq\n\tpopq %0\n\tcli" : "=r"(f) : : "memory");
    return f;
}

static inline void irq_restore(uintptr_t f) {
    asm volatile("pushq %0\n\tpopfq" : : "r"(f) : "memory", "cc");
}

static inline uintptr_t read_flags(void) {
    uintptr_t f;
    asm volatile("pushfq\n\tpopq %0" : "=r"(f) : : "memory");
    return f;
}

static uint64_t rng(void) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return g_rng;
}

static uint32_t text_off(uintptr_t pc) {
    return (uint32_t)(pc - (uintptr_t)_kernel_text_start);
}

static uintptr_t text_addr(uint32_t off) {
    return off ? (uintptr_t)_kernel_text_start + off : 0;
}

static uint32_t tid_of(const tcb_t *t) {
    return t && t->process ? t->process->pid : 0;
}

/* The kernel's memset and memcpy report to the checker (string.c): its own data is filled and copied by these, and no object
 * here is initialised or assigned as a whole, which the compiler may turn into a call of those two. */
static inline void rc_zero(void *p, size_t n) {
    asm volatile("rep stosb" : "+D"(p), "+c"(n) : "a"(0) : "memory");
}

static inline void rc_copy(void *d, const void *s, size_t n) {
    asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
}

static uint64_t peek(uintptr_t a, uint32_t size) {
    uint64_t v = 0;

    rc_copy(&v, (const void *)a, size > 8 ? 8 : size);
    return v;
}

/* ---- reports ------------------------------------------------------------------------ */

static const char *sym(uintptr_t pc, uintptr_t *off) {
    uintptr_t size;
    const char *n = pc ? ksym_lookup(pc, off, &size) : NULL;

    if (!n) *off = pc;
    return n ? n : "?";
}

static const char *rw(uint32_t kind) {
    return kind & RC_WRITE ? "write" : "read";
}

/* True the first time this pair of code addresses is seen for this kind. */
static bool first_time(uint8_t kind, uintptr_t a, uintptr_t b) {
    uint32_t x = text_off(a), y = text_off(b), h = (x * 2654435761u ^ y * 40503u ^ kind) % RC_SEEN;

    for (unsigned i = 0; i < RC_SEEN; i++) {
        unsigned k = (h + i) % RC_SEEN;

        if (!g_seen[k].count) {
            g_seen[k].a = x; g_seen[k].b = y; g_seen[k].kind = kind; g_seen[k].count = 1;
            g_stat.unique++;
            return true;
        }
        if (g_seen[k].a == x && g_seen[k].b == y && g_seen[k].kind == kind) { g_seen[k].count++; return false; }
    }
    return false;
}

static const char *where(uintptr_t addr) {
    return addr >= (uintptr_t)_kernel_data_start && addr < (uintptr_t)_kernel_data_end ? "kernel data" : "heap, page or stack";
}

/* Prints one report. Interrupts are off, no spinlock is held (the caller made sure), the checker is muted meanwhile. */
static void print(const struct report *r) {
    uintptr_t ao, bo;
    const char *an = sym(r->a_pc, &ao), *bn = sym(r->b_pc, &bo);
    const char *loc = where(r->addr);
    bool shown = false;

    g_stat.reports++;
    if (!first_time(r->kind, r->a_pc, r->b_pc)) return;
    /* One line of at most 200 characters (ksan_begin): the addresses first, they are what the host tool needs. */
    switch (r->kind) {
    case K_PREEMPT:
    case K_IRQ:
        shown = ksan_begin(KSAN_RACE, "%s [A=%#lx B=%#lx X=%#lx] tid %u %s %u at %s+%#lx, preempted; %s %u %s %u at %s+%#lx (%s)",
                           kind_text[r->kind], (unsigned long)r->a_pc, (unsigned long)r->b_pc, (unsigned long)r->addr,
                           r->a_tid, rw(r->a_kind), r->a_size, an, (unsigned long)ao, r->kind == K_IRQ ? "irq in tid" : "tid", r->b_tid,
                           rw(r->b_kind), r->b_size, bn, (unsigned long)bo, loc);
        break;
    case K_CHANGED:
        shown = ksan_begin(KSAN_RACE, "changed [A=%#lx B=0 X=%#lx] tid %u %s %u at %s+%#lx, preempted; value %#lx -> %#lx with no checked access (%s)",
                           (unsigned long)r->a_pc, (unsigned long)r->addr, r->a_tid, rw(r->a_kind), r->a_size, an, (unsigned long)ao,
                           (unsigned long)r->old, (unsigned long)r->now, loc);
        break;
    case K_GLOBAL:
        shown = ksan_begin(KSAN_RACE, "irq-data [A=%#lx B=%#lx X=%#lx] irq %s at %s+%#lx; task with interrupts on %s at %s+%#lx",
                           (unsigned long)r->a_pc, (unsigned long)r->b_pc, (unsigned long)r->addr, rw(r->a_kind), an, (unsigned long)ao,
                           rw(r->b_kind), bn, (unsigned long)bo);
        break;
    case K_PERCPU:
        shown = ksan_begin(KSAN_RACE, "percpu [A=%#lx B=0 X=%#lx] tid %u %s %u of this CPU's data through a pointer, interrupts on, at %s+%#lx",
                           (unsigned long)r->a_pc, (unsigned long)r->addr, r->a_tid, rw(r->a_kind), r->a_size, an, (unsigned long)ao);
        break;
    case K_NOLOCK:
        shown = ksan_begin(KSAN_RACE, "nolock [A=%#lx B=%#lx X=%#lx] tid %u without the big kernel lock %s %u at %s+%#lx; meanwhile tid %u %s %u at %s+%#lx (%s)",
                           (unsigned long)r->a_pc, (unsigned long)r->b_pc, (unsigned long)r->addr, r->a_tid, rw(r->a_kind), r->a_size, an,
                           (unsigned long)ao, r->b_tid, rw(r->b_kind), r->b_size, bn, (unsigned long)bo, loc);
        break;
    case K_STATE:
        shown = ksan_begin(KSAN_RACE, "state [A=%#lx B=0 X=0] tid %u marked not running (state %u) with interrupts on at %s+%#lx",
                           (unsigned long)r->a_pc, r->a_tid, (unsigned)r->old, an, (unsigned long)ao);
        break;
    }
    if (r->kind == K_SHARED) {
        LOG_WARN("RACE-INV: shared [A=%#lx B=%#lx X=%#lx] ctx %u %s at %s+%#lx with interrupts on and no mutex; ctx %u %s at %s+%#lx",
                 (unsigned long)r->a_pc, (unsigned long)r->b_pc, (unsigned long)r->addr, r->a_tid, rw(r->a_kind), an, (unsigned long)ao,
                 r->b_tid, rw(r->b_kind), bn, (unsigned long)bo);
        return;
    }
    if (!shown) return;
    if (r->have_bt) ksan_trace(r->kind == K_PREEMPT || r->kind == K_IRQ || r->kind == K_NOLOCK ? "the other access" : "the earlier access", r->bt, RC_BT);
    ksan_end(KSAN_RACE);
}

static void emit(const struct report *r, bool safe) {
    if (safe) {
        g_rc_reporting = 1;
        print(r);
        g_rc_reporting = 0;
    } else if (g_npending < RC_PENDING) {
        rc_copy(&g_pending[g_npending++], r, sizeof(*r));
    } else {
        g_stat.dropped++;
    }
}

static void flush_pending(void) {
    uintptr_t f = irq_off();

    g_rc_reporting = 1;
    for (unsigned i = 0; i < g_npending; i++) print(&g_pending[i]);
    g_npending = 0;
    for (unsigned i = 0; i < MAX_CPUS && g_nolock_reports; i++) {
        if (__atomic_load_n(&g_nolock[i].state, __ATOMIC_ACQUIRE) != W_REPORT) continue;
        print(&g_nolock[i].r);
        __atomic_sub_fetch(&g_nolock_reports, 1, __ATOMIC_RELAXED);
        __atomic_store_n(&g_nolock[i].state, W_IDLE, __ATOMIC_RELEASE);
    }
    g_rc_reporting = 0;
    irq_restore(f);
}

/* ---- watches ------------------------------------------------------------------------ */

static void watch_check(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc, const tcb_t *cur, bool in_irq) {
    uintptr_t f = irq_off();

    for (unsigned i = 0; i < RC_WATCHES; i++) {
        struct watch *w = &g_watch[i];

        if (!w->task || w->task == cur || w->hit) continue;
        /* Still on a CPU: this is its own switch (schedule() has made the next task current and saves the registers of the
         * one that leaves, its user FS base for one). Nothing else runs until finish_switch has cleared the flag. */
        if (w->task->on_cpu) continue;
        /* The scheduler bringing the watched task back (its state goes from ready to running in the context of the task that
         * leaves): the task's own scheduling fields, changed for it, not under it. */
        if (percpu_read(rc_switching) && a - (uintptr_t)w->task < sizeof(tcb_t)) continue;
        if (a >= w->addr + w->size || w->addr >= a + size || !((kind | w->kind) & RC_WRITE)) continue;
        w->hit = true;
        w->hit_irq = in_irq;
        w->hit_pc = pc;
        w->hit_addr = a;
        w->hit_size = size;
        w->hit_kind = kind;
        w->hit_tid = tid_of(cur);
        rc_zero(w->hit_bt, sizeof(w->hit_bt));
        ksan_capture(w->hit_bt, RC_BT);
        g_stat.conflicts++;
    }
    irq_restore(f);
}

static bool own_percpu(uintptr_t a);

static bool overlaps(uintptr_t a, uint32_t an, uint32_t ak, uintptr_t b, uint32_t bn, uint32_t bk) {
    return a < b + bn && b < a + an && ((ak | bk) & RC_WRITE);
}

/* An access by this CPU against the samples of the others that run without the big kernel lock. */
static void nolock_check(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc) {
    uintptr_t f = irq_off();
    uint32_t me = percpu_read(id);

    for (unsigned i = 0; i < MAX_CPUS; i++) {
        struct nolock_watch *w = &g_nolock[i];
        uint32_t was = W_ARMED;

        if (i == me || w->state != W_ARMED || !overlaps(a, size, kind, w->addr, w->size, w->kind)) continue;
        if (!__atomic_compare_exchange_n(&w->state, &was, W_CLAIMED, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) continue;
        if (!overlaps(a, size, kind, w->addr, w->size, w->kind)) {      /* armed for something else between the look and the claim */
            __atomic_store_n(&w->state, W_ARMED, __ATOMIC_RELEASE);
            continue;
        }
        w->r.b_pc = pc; w->r.b_tid = tid_of(cpu_current()); w->r.b_size = size; w->r.b_kind = kind;
        rc_zero(w->r.bt, sizeof(w->r.bt));
        ksan_capture(w->r.bt, RC_BT);
        w->r.have_bt = true;
        __atomic_store_n(&w->state, W_HIT, __ATOMIC_RELEASE);
    }
    irq_restore(f);
}

static void guard(void) { while (__atomic_test_and_set(&g_watch_guard, __ATOMIC_ACQUIRE)) asm volatile("pause" ::: "memory"); }
static void unguard(void) { __atomic_clear(&g_watch_guard, __ATOMIC_RELEASE); }

/* An access by code without the big kernel lock (interrupts off): against the task that the lock's holder has preempted in the middle of
 * something (g_watch), against the other CPUs' samples, and now and then as a sample of its own. */
static void nolock_access(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc) {
    struct nolock_watch *me = &g_nolock[percpu_read(id)];
    uintptr_t rsp;

    asm volatile("mov %%rsp, %0" : "=r"(rsp));
    if ((intptr_t)a >= 0 || a - rsp < 0x3000 || own_percpu(a)) return;
    g_nolock_accesses++;
    if (g_nolock_armed) nolock_check(a, size, kind, pc);
    if (g_nwatch) {
        guard();
        for (unsigned i = 0; i < RC_WATCHES; i++) {
            struct watch *w = &g_watch[i];

            if (!w->task || w->hit || w->task == cpu_current() || !overlaps(a, size, kind, w->addr, w->size, w->kind)) continue;
            w->hit_irq = false;
            w->hit_pc = pc; w->hit_addr = a; w->hit_size = size; w->hit_kind = kind; w->hit_tid = tid_of(cpu_current());
            rc_zero(w->hit_bt, sizeof(w->hit_bt));
            ksan_capture(w->hit_bt, RC_BT);
            w->hit = true;
        }
        unguard();
    }
    if (me->state != W_IDLE || (me->runs = me->runs * 1103515245u + 12345u + (uint32_t)g_seed) >> 16 >= 65536u / NOLOCK_EVERY) return;
    uint64_t old = peek(a, size);

    g_nolock_samples++;
    rc_zero(&me->r, sizeof(me->r));
    me->r.kind = K_NOLOCK;
    me->r.a_pc = pc; me->r.a_tid = tid_of(cpu_current()); me->r.a_size = size; me->r.a_kind = kind; me->r.addr = a; me->r.old = old;
    me->addr = a; me->size = size; me->kind = kind;
    __atomic_add_fetch(&g_nolock_armed, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&me->state, W_ARMED, __ATOMIC_SEQ_CST);
    for (unsigned i = 0; i < NOLOCK_SPINS && me->state == W_ARMED; i++) {
        ipi_poll();                                 /* the lock's holder may be waiting for this CPU's TLB */
        asm volatile("pause" ::: "memory");
    }
    uint32_t was = W_ARMED;
    bool hit = !__atomic_compare_exchange_n(&me->state, &was, W_IDLE, false, __ATOMIC_ACQUIRE, __ATOMIC_ACQUIRE);

    __atomic_sub_fetch(&g_nolock_armed, 1, __ATOMIC_RELAXED);
    if (!hit && peek(a, size) != old) {             /* no checked access seen: assembly, or an access too early to see the sample */
        me->r.b_pc = 0;
        hit = true;
    }
    if (!hit) return;
    while (me->state == W_CLAIMED) asm volatile("pause" ::: "memory");
    __atomic_add_fetch(&g_nolock_reports, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&me->state, W_REPORT, __ATOMIC_RELEASE);
}

/* Watches the address and lets the other runnable tasks run, as a clock event at this instruction could. */
static void sample(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc, tcb_t *cur) {
    uintptr_t f = irq_off();
    struct watch *w = NULL;
    struct report r;
    uint64_t switches;

    for (unsigned i = 0; i < RC_WATCHES && !w; i++)
        if (!g_watch[i].task) w = &g_watch[i];
    if (!w) { g_stat.noslot++; irq_restore(f); return; }
    g_stat.samples++;
    rc_zero(&r, sizeof(r));
    r.a_pc = pc; r.a_tid = tid_of(cur); r.a_size = size; r.a_kind = kind; r.addr = a;
    if (cur->state != TASK_RUNNING) {               /* a switch here would leave the task blocked for good: do not make one, say so */
        r.kind = K_STATE;
        r.old = (uint64_t)cur->state;
        emit(&r, true);
        irq_restore(f);
        return;
    }
    w->addr = a; w->size = size; w->kind = kind; w->pc = pc; w->hit = false;
    w->old = peek(a, size);
    w->task = cur;
    g_nwatch++;
    cur->rc_busy = 1;
    switches = g_switch_count;
    scheduler_racecheck_preempt();                  /* the others run; back here with interrupts off, perhaps on another CPU */
    if (g_switch_count != switches) g_stat.switched++;
    cur->rc_busy = 0;
    guard();
    w->task = NULL;
    unguard();
    g_nwatch--;
    if (w->hit) {
        r.kind = w->hit_irq ? K_IRQ : K_PREEMPT;
        r.b_pc = w->hit_pc; r.b_tid = w->hit_tid; r.b_size = w->hit_size; r.b_kind = w->hit_kind;
        rc_copy(r.bt, w->hit_bt, sizeof(r.bt));
        r.have_bt = true;
        emit(&r, true);
    } else if ((r.now = peek(a, size)) != w->old) {
        r.kind = K_CHANGED;
        r.old = w->old;
        emit(&r, true);
    }
    irq_restore(f);
}

/* ---- kernel data touched by interrupt handlers and by tasks with interrupts on ------- */

static void global_one(uint32_t gran, uint8_t bit, uintptr_t pc, uintptr_t addr) {
    uint32_t h = (gran * 2654435761u) >> (32 - RC_GLOB_BITS);
    struct glob *e = NULL;
    uintptr_t f;
    uint8_t fl, conflict;

    for (unsigned i = 0; i < 64; i++) {
        struct glob *c = &g_glob[(h + i) & ((1u << RC_GLOB_BITS) - 1)];

        if (c->gran == gran + 1) { e = c; break; }
        if (!c->gran) break;
    }
    if (e && (e->flags & bit)) return;              /* the common case: known already */
    f = irq_off();
    for (unsigned i = 0; i < 64 && !e; i++) {
        struct glob *c = &g_glob[(h + i) & ((1u << RC_GLOB_BITS) - 1)];

        if (c->gran == gran + 1) e = c;
        else if (!c->gran) { c->gran = gran + 1; g_stat.globals++; e = c; }
    }
    if (!e) { irq_restore(f); return; }
    e->flags |= bit;
    e->pc[__builtin_ctz(bit)] = text_off(pc);
    fl = e->flags;
    conflict = (uint8_t)(((fl & G_IRQ_W) && (fl & G_TASK_R) ? 1 : 0) | ((fl & G_IRQ_W) && (fl & G_TASK_W) ? 2 : 0) |
                         ((fl & G_IRQ_R) && (fl & G_TASK_W) ? 4 : 0));
    conflict &= (uint8_t)~e->reported;
    if (conflict) {
        e->reported |= conflict;
        for (unsigned c = 0; c < 3; c++) {          /* 0: handler writes, task reads; 1: both write; 2: handler reads, task writes */
            struct report r;

            if (!(conflict & (1u << c))) continue;
            rc_zero(&r, sizeof(r));
            r.kind = K_GLOBAL;
            r.addr = addr;
            r.a_kind = c == 2 ? 0 : RC_WRITE;
            r.a_pc = text_addr(e->pc[c == 2 ? 0 : 1]);
            r.b_kind = c == 0 ? 0 : RC_WRITE;
            r.b_pc = text_addr(e->pc[c == 0 ? 2 : 3]);
            emit(&r, false);                        /* printed at the next access made in a task with interrupts on */
        }
    }
    irq_restore(f);
}

static void global_track(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc, bool irq_on, bool in_irq) {
    uint8_t bit;
    uint32_t first = (uint32_t)((a - (uintptr_t)_kernel_data_start) >> 3), last = (uint32_t)((a + size - 1 - (uintptr_t)_kernel_data_start) >> 3);

    if (in_irq) bit = kind & RC_WRITE ? G_IRQ_W : G_IRQ_R;
    else if (irq_on) bit = kind & RC_WRITE ? G_TASK_W : G_TASK_R;
    else return;                                    /* a task with interrupts off: no handler runs meanwhile */
    if (last - first > 8) last = first + 8;         /* a large fill or copy: its start is enough to name it */
    for (uint32_t g = first; g <= last; g++) global_one(g, bit, pc, a);
}

/* ---- the inventory of shared memory --------------------------------------------------- */

static bool unit_of(uintptr_t a, uint64_t *unit) {
    if (a - RC_DIRECT_BASE < RC_DIRECT_SPAN) { *unit = (a - RC_DIRECT_BASE) >> 3; return true; }
    if (a >= (uintptr_t)_kernel_data_start && a < (uintptr_t)_kernel_data_end) {
        *unit = (1ull << 34) + ((a - (uintptr_t)_kernel_data_start) >> 3);
        return true;
    }
    return false;                                   /* kernel stacks, the vmalloc-like windows, user memory */
}

static struct share *share_find(uint64_t unit, bool create) {
    uint64_t key = unit + 1;
    uint32_t h = (uint32_t)((key * 0x9e3779b97f4a7c15ull) >> (64 - RC_SHARE_BITS));

    for (unsigned i = 0; i < 32; i++) {
        struct share *e = &g_share[(h + i) & ((1u << RC_SHARE_BITS) - 1)];

        if (e->key_lo == (uint32_t)key && e->key_hi == (uint8_t)(key >> 32)) return e;
        if (!e->key_lo && !e->key_hi) {
            if (!create) return NULL;
            rc_zero(e, sizeof(*e));
            e->key_lo = (uint32_t)key;
            e->key_hi = (uint8_t)(key >> 32);
            g_stat.units++;
            return e;
        }
    }
    if (create) g_stat.units_full++;
    return NULL;
}

static uint8_t *page_units(uint64_t unit) {
    return &g_page_units[((unit >> 9) * 2654435761u >> 7) & 0xFFFF];
}

/* Memory that is handed out again starts a new life: what the last owner did with it says nothing about the next. Called by
 * the heap (every object) and the page allocator. The slot keeps its key: an open-addressed table has no holes. */
void racecheck_forget(const void *addr, size_t size) {
    uint64_t first, last;
    uintptr_t f;

    if (!g_rc_on || !size || !unit_of((uintptr_t)addr, &first) || !unit_of((uintptr_t)addr + size - 1, &last)) return;
    f = irq_off();
    for (uint64_t u = first; u <= last;) {
        uint64_t page_end = u | 511, stop = page_end < last ? page_end : last;
        uint8_t *n = page_units(u);
        unsigned left = *n;                         /* units recorded in this page (and in pages that share the counter) */
        bool whole = !(u & 511) && stop == page_end;

        for (; u <= stop && left; u++) {
            struct share *e = share_find(u, false);

            if (e && e->last_pc) {
                uint32_t lo = e->key_lo;
                uint8_t hi = e->key_hi;

                rc_zero(e, sizeof(*e));
                e->key_lo = lo;
                e->key_hi = hi;
                if (left != 0xFF) left--;           /* a saturated counter: search the whole range */
            }
        }
        if (whole || !left) *n = (uint8_t)(left == 0xFF && !whole ? 0xFF : 0);
        else if (left != 0xFF) *n = (uint8_t)left;
        u = stop + 1;
    }
    irq_restore(f);
}

/* Records the access. True if the unit was last touched by another context and one of the two accesses writes: memory in
 * contended use, worth a forced preemption right here.
 *
 * A line is printed for a pair of accesses to the same bytes, by two contexts, at least one a write, of which one was made
 * "open": by a task with interrupts on and no mutex held, so the other could have run in the middle of it. Only memory that
 * had already changed hands twice when the open access was made counts: a structure that one task fills in and hands to
 * another (a new process, a request) changes hands once, and its filling-in is not a shared use. */
static bool share_track(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc, uint16_t ctx, bool open) {
    uint64_t unit, last_unit, first_unit;
    bool contended = false;
    uint8_t k = kind & RC_WRITE ? 2 : 1;
    uintptr_t f;

    if (!unit_of(a, &unit) || !unit_of(a + size - 1, &last_unit)) return false;
    first_unit = unit;
    if (last_unit - unit > 3) { last_unit = unit + 3; size = 32; }      /* a copy or fill: its first words stand for it */
    for (; unit <= last_unit; unit++) {
        struct share *e = share_find(unit, false);
        unsigned lo = unit == first_unit ? (unsigned)(a & 7) : 0, hi = unit == last_unit ? (unsigned)((a + size - 1) & 7) : 7;
        uint8_t m = (uint8_t)((0xFFu << lo) & (0xFFu >> (7 - hi)));
        bool established;

        /* The common case, without touching the table: the same context again, doing nothing new. (Read without the
         * interrupts off: an entry that changes under the reader costs at most one more pass through the slow path.) */
        if (e && e->last_pc && e->last_ctx == ctx && (e->last_kind & k) && (e->last_mask & m) == m &&
            (!open || e->changes < 2 || (e->has_open && e->open_ctx == ctx && (e->open_kind & k) && (e->open_mask & m) == m)))
            continue;
        f = irq_off();
        if (!(e = share_find(unit, true))) { irq_restore(f); break; }
        established = e->changes >= 2;
        if (!e->last_pc) {                          /* first access of this life */
            uint8_t *n = page_units(unit);

            if (*n != 0xFF) (*n)++;
            e->last_kind = 0;
            e->last_mask = 0;
        } else if (e->last_ctx != ctx) {
            if ((e->last_mask & m) && ((e->last_kind | k) & 2)) contended = true;
            if (established && !e->reported) {
                struct report r;
                bool hit = false;

                rc_zero(&r, sizeof(r));
                r.kind = K_SHARED;
                r.addr = a;
                if (e->has_open && e->open_ctx != ctx && (e->open_mask & m) && ((e->open_kind | k) & 2)) {     /* their open access, this one */
                    r.a_pc = text_addr(e->open_pc); r.a_tid = e->open_ctx; r.a_kind = e->open_kind & 2 ? RC_WRITE : 0;
                    r.b_pc = pc; r.b_tid = ctx; r.b_kind = kind;
                    hit = true;
                } else if (open && (e->last_mask & m) && ((e->last_kind | k) & 2)) {                               /* this open access, their last */
                    r.a_pc = pc; r.a_tid = ctx; r.a_kind = kind;
                    r.b_pc = text_addr(e->last_pc); r.b_tid = e->last_ctx; r.b_kind = e->last_kind & 2 ? RC_WRITE : 0;
                    hit = true;
                }
                if (hit) {
                    g_stat.shared++;
                    e->reported = 1;                /* one line per unit and life; the pairs of code addresses are counted once */
                    emit(&r, false);
                }
            }
            if (e->changes < 3) e->changes++;
            e->last_kind = 0;                       /* what this context does with it, from here on */
            e->last_mask = 0;
        }
        if (e->last_ctx != ctx || !e->last_pc || (k & 2 && !(e->last_kind & 2))) e->last_pc = text_off(pc);   /* its first access, or first write */
        e->last_ctx = ctx;
        e->last_kind |= k;
        e->last_mask |= m;
        if (open && established) {
            if (!e->has_open || e->open_ctx != ctx) { e->open_kind = 0; e->open_mask = 0; }
            if (!e->has_open || e->open_ctx != ctx || (k & 2 && !(e->open_kind & 2))) e->open_pc = text_off(pc);
            e->has_open = 1;
            e->open_ctx = ctx;
            e->open_kind |= k;
            e->open_mask |= m;
        }
        irq_restore(f);
    }
    return contended;
}

/* ---- per-CPU data -------------------------------------------------------------------- */

static bool own_percpu(uintptr_t a) {
    uint32_t me = percpu_read(id);

    if (a - (uintptr_t)&g_cpus[me] < sizeof(g_cpus[0])) return true;
    for (unsigned i = 0; i < g_narrays; i++)
        if (me < g_arrays[i].n && a - (g_arrays[i].base + me * g_arrays[i].elem) < g_arrays[i].elem) return true;
    return false;
}

void racecheck_percpu_array(const void *base, size_t elem_size, unsigned n) {
    if (g_narrays == RC_ARRAYS) return;
    g_arrays[g_narrays].base = (uintptr_t)base;
    g_arrays[g_narrays].elem = elem_size;
    g_arrays[g_narrays].n = n;
    g_narrays++;
}

/* ---- the access hook ----------------------------------------------------------------- */

static struct site *site_of(uintptr_t pc) {
    uint32_t off = text_off(pc), h = (off * 2654435761u) >> (32 - RC_SITE_BITS);

    for (unsigned i = 0; i < 8; i++) {
        struct site *s = &g_site[(h + i) & ((1u << RC_SITE_BITS) - 1)];

        if (s->pc == off) return s;
        if (!s->pc) {
            uintptr_t f = irq_off();

            if (!s->pc) {
                s->pc = off;
                s->skip = (uint32_t)(rng() & 3);    /* which of its first runs is sampled depends on the seed */
                g_stat.sites++;
            }
            irq_restore(f);
            if (s->pc == off) return s;
        }
    }
    return NULL;
}

static void access(uintptr_t a, uint32_t size, uint32_t kind, uintptr_t pc) {
    uintptr_t flags, rsp;
    tcb_t *cur;
    bool irq_on, in_irq, idle, open, contended;
    struct site *s;
    uint16_t ctx;

    if (g_rc_reporting || percpu_read(in_nmi)) return;
    cur = cpu_current();
    if (!cur || !cur->process || cur->rc_off) return;
    if (!bkl_held()) {
        if (percpu_read(fast)) nolock_access(a, size, kind, pc);
        return;
    }
    if (g_nolock_armed) nolock_check(a, size, kind, pc);
    flags = read_flags();
    irq_on = (flags & 0x200) != 0;
    in_irq = lockdep_irq_depth() != 0;
    idle = cur->process->pid == 0;
    g_stat.accesses++;
    if (g_nwatch) watch_check(a, size, kind, pc, cur, in_irq);
    /* A task switch in progress (run queue locked, interrupts off): hundreds of accesses to the two tasks and the queue, on
     * every switch. Compared with the watch above, not recorded: the cost would be a slice per switch. */
    if (percpu_read(rc_switching)) return;
    if (a >= (uintptr_t)_kernel_data_start && a < (uintptr_t)_kernel_data_end) global_track(a, size, kind, pc, irq_on, in_irq);
    /* A task that a clock event could switch out at this instruction, and that no mutex shields from the others. */
    open = irq_on && !in_irq && !cur->rc_mutexes;
    ctx = in_irq ? CTX_IRQ : idle ? (uint16_t)(CTX_IDLE + percpu_read(id)) : (uint16_t)cur->process->pid;
    contended = (intptr_t)a < 0 && share_track(a, size, kind, pc, ctx, open);
    if (!irq_on || in_irq) return;
    g_stat.preemptible++;
    if (g_npending || g_nolock_reports) flush_pending();
    if (!idle && a >= (uintptr_t)_kernel_data_start && a < (uintptr_t)_kernel_data_end && own_percpu(a)) {     /* an idle task never moves */
        struct report r;
        uintptr_t f = irq_off();

        rc_zero(&r, sizeof(r));
        r.kind = K_PERCPU; r.a_pc = pc; r.a_tid = tid_of(cur); r.a_size = size; r.a_kind = kind; r.addr = a;
        emit(&r, true);
        irq_restore(f);
    }
    if (cur->rc_busy || (intptr_t)a >= 0) return;   /* inside the forced switch itself; a user address (may fault) */
    asm volatile("mov %%rsp, %0" : "=r"(rsp));
    if (a - rsp < 0x3000) return;                    /* this task's own stack frames */
    /* A switch needs someone to switch to: only the runs of a site during which another task waits for the CPU (or another CPU
     * for the big kernel lock) count, so a site is sampled the first times a preemption there can change anything. */
    if (!scheduler_racecheck_others()) return;
    if (!(s = site_of(pc))) return;
    s->runs++;
    if (contended && s->boost < RC_BOOST) {         /* the unit was last used by someone else: try it now, a few times per site */
        if (g_nwatch) return;
        s->boost++;
    } else {
        if (s->skip) { s->skip--; return; }
        /* One watch at a time: the tasks that run meanwhile must get as far as a clock event would let them, and a sample of
         * their own would switch back at once. This site is sampled at its next run instead. */
        if (g_nwatch) return;
        s->samples++;
        {
            uint32_t shift = s->samples / 2 > g_max_shift ? g_max_shift : s->samples / 2;

            s->skip = (uint32_t)(rng() % (2u << shift));
        }
    }
    sample(a, size, kind, pc, cur);
}

#define HOOK(a, size, kind) do { if (__builtin_expect(g_rc_on, 0)) access((uintptr_t)(a), (size), (kind), (uintptr_t)__builtin_return_address(0)); } while (0)

void __tsan_init(void) {}
void __tsan_read1(void *a) { HOOK(a, 1, 0); }
void __tsan_read2(void *a) { HOOK(a, 2, 0); }
void __tsan_read4(void *a) { HOOK(a, 4, 0); }
void __tsan_read8(void *a) { HOOK(a, 8, 0); }
void __tsan_read16(void *a) { HOOK(a, 16, 0); }
void __tsan_write1(void *a) { HOOK(a, 1, RC_WRITE); }
void __tsan_write2(void *a) { HOOK(a, 2, RC_WRITE); }
void __tsan_write4(void *a) { HOOK(a, 4, RC_WRITE); }
void __tsan_write8(void *a) { HOOK(a, 8, RC_WRITE); }
void __tsan_write16(void *a) { HOOK(a, 16, RC_WRITE); }
void __tsan_unaligned_read2(void *a) { HOOK(a, 2, 0); }
void __tsan_unaligned_read4(void *a) { HOOK(a, 4, 0); }
void __tsan_unaligned_read8(void *a) { HOOK(a, 8, 0); }
void __tsan_unaligned_read16(void *a) { HOOK(a, 16, 0); }
void __tsan_unaligned_write2(void *a) { HOOK(a, 2, RC_WRITE); }
void __tsan_unaligned_write4(void *a) { HOOK(a, 4, RC_WRITE); }
void __tsan_unaligned_write8(void *a) { HOOK(a, 8, RC_WRITE); }
void __tsan_unaligned_write16(void *a) { HOOK(a, 16, RC_WRITE); }
void __tsan_volatile_read1(void *a) { HOOK(a, 1, RC_VOLATILE); }
void __tsan_volatile_read2(void *a) { HOOK(a, 2, RC_VOLATILE); }
void __tsan_volatile_read4(void *a) { HOOK(a, 4, RC_VOLATILE); }
void __tsan_volatile_read8(void *a) { HOOK(a, 8, RC_VOLATILE); }
void __tsan_volatile_read16(void *a) { HOOK(a, 16, RC_VOLATILE); }
void __tsan_volatile_write1(void *a) { HOOK(a, 1, RC_VOLATILE | RC_WRITE); }
void __tsan_volatile_write2(void *a) { HOOK(a, 2, RC_VOLATILE | RC_WRITE); }
void __tsan_volatile_write4(void *a) { HOOK(a, 4, RC_VOLATILE | RC_WRITE); }
void __tsan_volatile_write8(void *a) { HOOK(a, 8, RC_VOLATILE | RC_WRITE); }
void __tsan_volatile_write16(void *a) { HOOK(a, 16, RC_VOLATILE | RC_WRITE); }
void __tsan_read_range(void *a, uintptr_t n) { if (n) HOOK(a, (uint32_t)n, RC_RANGE); }
void __tsan_write_range(void *a, uintptr_t n) { if (n) HOOK(a, (uint32_t)n, RC_RANGE | RC_WRITE); }

void racecheck_range(const void *addr, size_t size, bool write, uintptr_t pc) {
    if (g_rc_on && size) access((uintptr_t)addr, size > 0x7fffffffu ? 0x7fffffffu : (uint32_t)size, RC_RANGE | (write ? RC_WRITE : 0), pc);
}

/* The compiler turns the atomic builtins of instrumented files into these. An atomic operation is one instruction and meant to
 * be shared, so it is done, not checked. This file is not instrumented: the builtins below are the real instructions. */
#define ATOMICS(bits, type)                                                                                              \
    type __tsan_atomic##bits##_load(const volatile type *a, int mo) { (void)mo; return __atomic_load_n(a, __ATOMIC_SEQ_CST); } \
    void __tsan_atomic##bits##_store(volatile type *a, type v, int mo) { (void)mo; __atomic_store_n(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_exchange(volatile type *a, type v, int mo) { (void)mo; return __atomic_exchange_n(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_add(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_add(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_sub(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_sub(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_and(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_and(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_or(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_or(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_xor(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_xor(a, v, __ATOMIC_SEQ_CST); } \
    type __tsan_atomic##bits##_fetch_nand(volatile type *a, type v, int mo) { (void)mo; return __atomic_fetch_nand(a, v, __ATOMIC_SEQ_CST); } \
    int __tsan_atomic##bits##_compare_exchange_strong(volatile type *a, type *c, type v, int mo, int fmo) {             \
        (void)mo; (void)fmo; return __atomic_compare_exchange_n(a, c, v, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }      \
    int __tsan_atomic##bits##_compare_exchange_weak(volatile type *a, type *c, type v, int mo, int fmo) {               \
        (void)mo; (void)fmo; return __atomic_compare_exchange_n(a, c, v, 1, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); }

ATOMICS(8, uint8_t)
ATOMICS(16, uint16_t)
ATOMICS(32, uint32_t)
ATOMICS(64, uint64_t)

/* ---- control ------------------------------------------------------------------------- */

/* The heap frees an object (pc: who asked): a write to all of it for a task that was preempted while it used it, and the end
 * of what the inventory knows about it. */
void racecheck_freed(const void *addr, size_t size, uintptr_t pc) {
    if (!g_rc_on || !size || !bkl_held() || g_rc_reporting || percpu_read(in_nmi)) return;
    if (g_nolock_armed) nolock_check((uintptr_t)addr, (uint32_t)size, RC_WRITE | RC_RANGE, pc ? pc : (uintptr_t)__builtin_return_address(0));
    if (g_nwatch) watch_check((uintptr_t)addr, (uint32_t)size, RC_WRITE | RC_RANGE, pc ? pc : (uintptr_t)__builtin_return_address(0),
                              cpu_current(), lockdep_irq_depth() != 0);
    racecheck_forget(addr, size);
}

void racecheck_mutex(int delta) {
    tcb_t *t = g_rc_on ? cpu_current() : NULL;

    if (!t) return;
    if (delta > 0 && t->rc_mutexes < 255) t->rc_mutexes++;
    if (delta < 0 && t->rc_mutexes) t->rc_mutexes--;
}

void racecheck_off(void) {
    tcb_t *t = g_rc_on ? cpu_current() : NULL;

    if (t) t->rc_off++;
}

void racecheck_on(void) {
    tcb_t *t = g_rc_on ? cpu_current() : NULL;

    if (t && t->rc_off) t->rc_off--;
}

void racecheck_init(void) {
    char v[24];
    uint64_t n;

    if (cmdline_get("coal.race", 0, v, sizeof(v))) {
        g_rc_panic = !strcmp(v, "panic");
        g_rc_disabled = !strcmp(v, "off");
    }
    if ((cmdline_get("coal.raceseed", 0, v, sizeof(v)) || cmdline_get("coal.seed", 0, v, sizeof(v))) && cmdline_number(v, NULL, &n)) g_seed = n;
    if (cmdline_get("coal.racemax", 0, v, sizeof(v)) && cmdline_number(v, NULL, &n) && n < 30) g_max_shift = (uint32_t)n;
    g_rng ^= (g_seed + 1) * 0xbf58476d1ce4e5b9ull;
    for (int i = 0; i < 8; i++) rng();
}

void racecheck_start(void) {
    if (g_rc_disabled) return;
    LOG_INFO("preemption race checker on: seed %lu, mode %s", (unsigned long)g_seed, g_rc_panic ? "panic" : "warn");
    g_rc_on = 1;
}

void racecheck_summary(void) {
    int was = g_rc_on;

    if (!was) return;
    g_rc_on = 0;
    if (g_npending || g_nolock_reports) flush_pending();
    if (g_nolock_accesses) kprintf("RACE-NOLOCK: accesses %lu samples %lu", (unsigned long)g_nolock_accesses, (unsigned long)g_nolock_samples);
    kprintf("RACE-STAT: seed %lu accesses %lu preemptible %lu sites %lu samples %lu switched %lu conflicts %lu reports %lu unique %lu dropped %lu noslot %lu globals %lu units %lu units_full %lu shared %lu",
            (unsigned long)g_seed, (unsigned long)g_stat.accesses, (unsigned long)g_stat.preemptible, (unsigned long)g_stat.sites,
            (unsigned long)g_stat.samples, (unsigned long)g_stat.switched, (unsigned long)g_stat.conflicts, (unsigned long)g_stat.reports,
            (unsigned long)g_stat.unique, (unsigned long)g_stat.dropped, (unsigned long)g_stat.noslot, (unsigned long)g_stat.globals,
            (unsigned long)g_stat.units, (unsigned long)g_stat.units_full, (unsigned long)g_stat.shared);
    g_rc_on = was;
}

#endif
