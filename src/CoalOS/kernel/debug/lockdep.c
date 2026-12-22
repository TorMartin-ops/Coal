/**
 * @file lockdep.c
 * @brief Lock-order and atomic-context checker (see lockdep.h).
 *
 * Every spinlock holder runs with interrupts off, so one stack of held locks per CPU is exact: an interrupt handler only ever
 * runs with nothing held and leaves with nothing held. Per CPU, not one global: a system call that runs without the big kernel
 * lock (syscall_fast.c) takes spinlocks while the lock's holder takes others on another CPU. The class table is shared: new
 * classes are made under g_graph (a raw lock, not itself checked), the bits of the order graph are set with atomic ors.
 * The NMI handler runs on every CPU at once, also inside a CPU's own spinlock sections: its acquires and releases are not
 * tracked (a log lock its CPU had was reported as a recursive acquire).
 */
#include <kernel/debug/lockdep.h>
#include <kernel/debug/ksan.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/percpu.h>

#define MAX_CLASSES 64
#define MAX_HELD    LOCKDEP_MAX_HELD

static struct { const char *site; uint64_t after; uint64_t reported; } g_class[MAX_CLASSES] = { { "unclassified", 0, 0 } };
static unsigned g_nclasses = 1;                 /* class 0 is "no class yet" */
static struct lockdep_state g_boot_st;          /* the boot CPU's until its %gs works; then percpu.lockdep */
static volatile uint8_t g_graph;

/* This CPU's state. Call with interrupts off: a task that is moved to another CPU would go on with the state of the one it left. */
static inline struct lockdep_state *cur_st(void) {
    return __builtin_expect(g_percpu_ready, 1) ? &this_cpu()->lockdep : &g_boot_st;
}

/* The two counters, in one instruction each, for callers with interrupts on (percpu_read). */
static inline unsigned cur_nheld(void) { return __builtin_expect(g_percpu_ready, 1) ? percpu_read(lockdep.nheld) : g_boot_st.nheld; }
unsigned lockdep_irq_depth(void) { return __builtin_expect(g_percpu_ready, 1) ? percpu_read(lockdep.irq_depth) : g_boot_st.irq_depth; }

/* In the functions below `st` is cur_st(). */
#define g_held      st->held
#define g_nheld     st->nheld
#define g_irq_depth st->irq_depth

static uintptr_t graph_lock(void) {
    uintptr_t flags = local_irq_save();

    while (__atomic_test_and_set(&g_graph, __ATOMIC_ACQUIRE)) asm volatile("pause" ::: "memory");
    return flags;
}

static void graph_unlock(uintptr_t flags) {
    __atomic_clear(&g_graph, __ATOMIC_RELEASE);
    local_irq_restore(flags);
}

void lockdep_switch(struct lockdep_state *prev, const struct lockdep_state *next) {
    struct lockdep_state *st = cur_st();

    *prev = *st;
    *st = *next;
}

extern char _kernel_data_start[], _kernel_data_end[];

static uint16_t new_class(const char *site) {
    for (unsigned i = 1; i < g_nclasses; i++)           /* the same site is the same class */
        if (g_class[i].site == site)
            return (uint16_t)i;
    unsigned idx = g_nclasses;
    if (idx == MAX_CLASSES)
        return 0;
    g_class[idx].site = site;
    __atomic_store_n(&g_nclasses, idx + 1, __ATOMIC_RELEASE);
    return (uint16_t)idx;
}

void lockdep_class_init(void *lock, uint16_t *cls, const char *site) {
    uintptr_t flags = graph_lock();

    *cls = new_class(site);
    graph_unlock(flags);
    (void)lock;
}

/* A static lock nobody initialised is its own class, named by its address. */
static uint16_t class_of(void *lock, uint16_t *cls) {
    static char names[MAX_CLASSES][24];

    if (*cls || (uintptr_t)lock < (uintptr_t)_kernel_data_start || (uintptr_t)lock >= (uintptr_t)_kernel_data_end)
        return *cls;
    uintptr_t flags = graph_lock();
    unsigned idx = g_nclasses;
    if (*cls || idx == MAX_CLASSES) {           /* another CPU named it meanwhile */
        graph_unlock(flags);
        return *cls;
    }
    char *n = names[idx];
    uintptr_t a = (uintptr_t)lock;
    n[0] = 's'; n[1] = 't'; n[2] = '@';
    for (int i = 0; i < 16; i++)
        n[3 + i] = "0123456789abcdef"[(a >> (60 - 4 * i)) & 15];
    n[19] = 0;
    g_class[idx].site = n;
    __atomic_store_n(&g_nclasses, idx + 1, __ATOMIC_RELEASE);
    *cls = (uint16_t)idx;
    graph_unlock(flags);
    return (uint16_t)idx;
}

static bool reaches(uint16_t from, uint16_t to) {
    uint64_t seen = 1ull << from, todo = 1ull << from;

    while (todo) {
        unsigned c = (unsigned)__builtin_ctzll(todo);
        todo &= todo - 1;
        if (g_class[c].after & (1ull << to))
            return true;
        uint64_t next = g_class[c].after & ~seen;
        seen |= next;
        todo |= next;
    }
    return false;
}

static const char *name_of(uintptr_t ip, uintptr_t *off) {
    uintptr_t size;
    const char *n = ksym_lookup(ip, off, &size);

    return n ? n : "?";
}

static void hold(struct lockdep_state *st, void *lock, uint16_t c, uintptr_t ip) {
    if (g_nheld < MAX_HELD) {
        g_held[g_nheld].lock = lock;
        g_held[g_nheld].cls = c;
        g_held[g_nheld].ip = ip;
    }
    g_nheld++;
}

void lockdep_acquire(void *lock, uint16_t *cls, uintptr_t ip) {
    if (cpu_in_nmi()) return;
    struct lockdep_state *st = cur_st();        /* interrupts are off: the caller is taking a spinlock */
    uint16_t c = class_of(lock, cls);
    uintptr_t off;

    for (unsigned i = 0; i < g_nheld; i++)
        if (g_held[i].lock == lock) {
            const char *n = name_of(g_held[i].ip, &off);
            if (ksan_begin(KSAN_LOCK, "recursive acquire of %p (%s), already held since %s+%#lx: deadlock",
                           lock, g_class[c].site, n, (unsigned long)off))
                ksan_halt("LOCKDEP: recursive acquire");
            return;
        }
    if (c) {
        for (unsigned i = 0; i < g_nheld; i++) {
            uint16_t h = g_held[i].cls;
            if (!h || h == c)
                continue;
            if (g_class[h].after & (1ull << c)) continue;       /* a known order: checked when it was new */
            if (reaches(c, h) && !(__atomic_fetch_or(&g_class[h].reported, 1ull << c, __ATOMIC_RELAXED) & (1ull << c))) {
                const char *n = name_of(g_held[i].ip, &off);
                if (ksan_begin(KSAN_LOCK, "lock order inversion: %s taken while holding %s (held since %s+%#lx), "
                               "but %s was elsewhere taken while holding %s", g_class[c].site, g_class[h].site, n,
                               (unsigned long)off, g_class[h].site, g_class[c].site))
                    ksan_end(KSAN_LOCK);
            }
            __atomic_fetch_or(&g_class[h].after, 1ull << c, __ATOMIC_RELAXED);
        }
    }
    hold(st, lock, c, ip);
}

void lockdep_acquired_try(void *lock, uint16_t *cls, uintptr_t ip) {
    if (!cpu_in_nmi()) hold(cur_st(), lock, class_of(lock, cls), ip);
}

void lockdep_release(void *lock, uint16_t cls) {
    if (cpu_in_nmi()) return;
    struct lockdep_state *st = cur_st();

    for (unsigned i = g_nheld > MAX_HELD ? MAX_HELD : g_nheld; i-- > 0;)
        if (g_held[i].lock == lock) {
            for (unsigned j = i; j + 1 < MAX_HELD && j + 1 < g_nheld; j++)
                g_held[j] = g_held[j + 1];
            g_nheld--;
            return;
        }
    if (g_nheld > MAX_HELD) {
        g_nheld--;
        return;
    }
    ksan_report(KSAN_LOCK, "release of %p (%s), which is not held", lock, g_class[cls].site);
}

void lockdep_irq_enter(void) { cur_st()->irq_depth++; }       /* interrupts are off in every gate ... */
void lockdep_irq_exit(void) { uintptr_t f = local_irq_save(); cur_st()->irq_depth--; local_irq_restore(f); }  /* ... a handler may turn them on */

void lockdep_might_sleep(const char *what) {
    if (__builtin_expect(!lockdep_irq_depth() && !cur_nheld(), 1)) return;      /* called with interrupts on: no pointer to this CPU */
    uintptr_t off, flags = local_irq_save();
    struct lockdep_state *st = cur_st();

    if (g_irq_depth)
        ksan_report(KSAN_LOCK, "%s may sleep inside an interrupt handler", what);
    else if (g_nheld) {
        const char *n = name_of(g_held[g_nheld - 1 < MAX_HELD ? g_nheld - 1 : MAX_HELD - 1].ip, &off);
        ksan_report(KSAN_LOCK, "%s may sleep with %u spinlock(s) held (innermost taken at %s+%#lx)", what, g_nheld,
                    n, (unsigned long)off);
    }
    local_irq_restore(flags);
}

void lockdep_schedule(void) {
    if (__builtin_expect(!cur_nheld(), 1)) return;
    uintptr_t off, flags = local_irq_save();
    struct lockdep_state *st = cur_st();

    if (g_nheld) {
        const char *n = name_of(g_held[g_nheld - 1 < MAX_HELD ? g_nheld - 1 : MAX_HELD - 1].ip, &off);
        ksan_report(KSAN_LOCK, "schedule() with %u spinlock(s) held (innermost taken at %s+%#lx)", g_nheld, n,
                    (unsigned long)off);
    }
    local_irq_restore(flags);
}

unsigned lockdep_bkl_release(void) {
    struct lockdep_state *st = cur_st();
    unsigned depth = g_irq_depth;

    if (g_nheld) {
        uintptr_t off;
        const char *n = name_of(g_held[g_nheld - 1 < MAX_HELD ? g_nheld - 1 : MAX_HELD - 1].ip, &off);

        ksan_report(KSAN_LOCK, "big kernel lock released at a task switch with %u spinlock(s) held (innermost taken at %s+%#lx)",
                    g_nheld, n, (unsigned long)off);
    }
    g_irq_depth = 0;
    return depth;
}

void lockdep_bkl_reacquire(unsigned irq_depth) {
    struct lockdep_state *st = cur_st();

    if (g_nheld || g_irq_depth)
        ksan_report(KSAN_LOCK, "big kernel lock taken with %u spinlock(s) and interrupt depth %u left by the wait for it",
                    g_nheld, g_irq_depth);
    g_irq_depth = (uint16_t)irq_depth;
}

void lockdep_no_locks(const char *what) {
    if (__builtin_expect(!cur_nheld(), 1)) return;
    uintptr_t flags = local_irq_save();
    struct lockdep_state *st = cur_st();

    if (g_nheld) {
        ksan_report(KSAN_LOCK, "%u spinlock(s) still held at %s", g_nheld, what);
        g_nheld = 0;                            /* resynchronise: the leaked lock would flag everything after it */
    }
    local_irq_restore(flags);
}
