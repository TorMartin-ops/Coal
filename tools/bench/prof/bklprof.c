/* QEMU TCG plugin: who holds the big kernel lock, in guest instructions, on every virtual CPU (args out=PATH,syms=FILE[,segs=PATH]).
 *
 * Wall time on a host with fewer cores than the guest has CPUs says nothing about a lock, instructions do. Each instruction of a virtual
 * CPU is in one of five states: user, held (from the return of bkl_lock to bkl_unlock, or to user mode with one CPU, where the release is
 * an inline store), wait (inside bkl_lock, IPIs taken there included), open (kernel code without the lock) and idle (the idle task, with
 * or without the lock). `held` and `open` are charged to the system call (its sc_* function) or the exception or interrupt handler that
 * came from user mode; a task switched out takes its site along (tasks are told apart by their kernel stack, whose address the first
 * push of scheduler_finish_switch shows). Interrupts taken in the kernel are charged to what they interrupted.
 *
 * Recording starts and stops at each getpriority system call (guest program mark: MARK CMD...), so boot and warm-up do not count.
 * OUT: "total STATE vcpu n", "acquire vcpu n", "site NAME entries held open", "fn SITE FUNCTION held". SEGS, for tools/bench/bkl_model.py: one
 * line per hold, "task user_insns_since_the_last_hold open_insns site held_insns". */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qemu-plugin.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
#define KERNEL_HALF 0xffff800000000000ull
#define STACKS      0xffffc00000000000ull       /* KERNEL_STACK_VADDR_START, slots of KSTACK_PAGES + 1 pages */
#define STACK_SLOT  0x5000ull
#define SLOTS       4096
#define VCPUS       16
enum { USER, HELD, WAIT, OPEN, IDLE, STATES };
static const char *const state_name[STATES] = { "user", "held", "wait", "open", "idle" };
enum { F_SYSCALL = 1, F_LOCK = 2, F_LOCKING = 4, F_UNLOCK = 8, F_IRQ = 16, F_FINISH = 32, F_START = 64, F_HANDLER = 128, F_MARK = 256, F_ENTRY = 512, F_FAST = 1024 };
struct sym { uint64_t addr; char *name; unsigned flags; };
struct blk { uint64_t pc; uint32_t insns; int fn; unsigned flags; };
struct cell { int site, fn; uint64_t n; struct cell *next; };
#define CELLS 8192
struct cpu {
    int state, site, at_entry, irq, slot, idle, hold_site;
    uint64_t total[STATES], acquires, seg_user, seg_open, seg_held;
    uint64_t *entries, *held, *open;
    struct cell *cells[CELLS];
} __attribute__((aligned(64)));
static struct cpu cpus[VCPUS];
static struct { int site; uint64_t user, open; } task[SLOTS];
static struct sym *syms;
static int nsyms, newtask;
static volatile int on;
static const char *out = "bkl.out";
static FILE *segs;

static void charge_fn(struct cpu *c, int fn, uint32_t n) {
    struct cell **b = &c->cells[((unsigned)c->site * 31u + (unsigned)fn) % CELLS], *x;
    for (x = *b; x; x = x->next) if (x->site == c->site && x->fn == fn) { x->n += n; return; }
    x = calloc(1, sizeof *x);
    x->site = c->site; x->fn = fn; x->n = n; x->next = *b; *b = x;
}

static void seg_end(struct cpu *c) {
    if (segs && on && !c->idle && c->seg_held)
        fprintf(segs, "%d %" PRIu64 " %" PRIu64 " %s %" PRIu64 "\n", c->slot, c->seg_user, c->seg_open, syms[c->site].name, c->seg_held);
    if (c->seg_held) c->seg_user = c->seg_open = c->seg_held = 0;
}

/* The first store of scheduler_finish_switch: the stack, and with it the task, that runs on this CPU now. */
static void finish_mem(unsigned v, qemu_plugin_meminfo_t info, uint64_t va, void *u) {
    struct cpu *c = &cpus[v];
    int slot = va >= STACKS && va < STACKS + (1ull << 30) ? (int)((va - STACKS) / STACK_SLOT) % SLOTS : -1;
    (void)info; (void)u;
    if (slot == c->slot && c->idle == (slot < 0)) return;
    seg_end(c);                                     /* the hold goes on in another task: a new piece of it */
    if (c->slot >= 0) { task[c->slot].site = c->site; task[c->slot].user = c->seg_user; task[c->slot].open = c->seg_open; }
    c->slot = slot;
    c->idle = slot < 0;
    if (slot >= 0) { c->site = task[slot].site; c->seg_user = task[slot].user; c->seg_open = task[slot].open; task[slot].user = task[slot].open = 0; }
    c->at_entry = 0;
}

static void tb_exec(unsigned v, void *u) {
    const struct blk *b = u;
    struct cpu *c = &cpus[v];

    if (b->pc < KERNEL_HALF) {
        if (c->state == HELD) seg_end(c);
        c->state = USER;
        c->idle = 0;
        c->at_entry = 1;
        if (on) { c->total[USER] += b->insns; c->seg_user += b->insns; }
        return;
    }
    if (c->state == USER) { c->state = OPEN; c->site = b->fn; if (on) c->entries[b->fn]++; }
    if (b->flags) {
        if (c->state == WAIT) {
            if (b->flags & F_LOCKING) c->irq = 0;
            else if (b->flags & F_IRQ) c->irq = 1;
            else if (!c->irq) c->state = HELD;
        }
        if (b->flags & F_LOCK) { c->state = WAIT; c->irq = 0; if (on) c->acquires++; }
        /* one CPU: the entry takes the lock with a plain store, so the handler is the first sign of it */
        if (c->state == OPEN && (b->flags & F_SYSCALL) && !(b->flags & F_FAST)) c->state = HELD;
        if (c->at_entry && (b->flags & (F_SYSCALL | F_HANDLER))) {
            if (on) { c->entries[c->site]--; c->entries[b->fn]++; }
            c->site = b->fn;
            c->at_entry = 0;
            if (b->flags & F_MARK) { on = !on; }
        }
        if (b->flags & F_START) c->site = newtask;
        if ((b->flags & F_UNLOCK) && c->state == HELD) { seg_end(c); c->state = OPEN; }
    } else if (c->state == WAIT && !c->irq) c->state = HELD;
    if (!on) return;
    c->total[c->idle ? IDLE : c->state] += b->insns;
    if (c->idle) return;
    if (c->state == HELD) { c->held[c->site] += b->insns; c->seg_held += b->insns; charge_fn(c, b->fn, b->insns); }
    else if (c->state == OPEN) { c->open[c->site] += b->insns; c->seg_open += b->insns; }
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb) {
    struct blk *b = calloc(1, sizeof *b);
    (void)id;
    b->pc = qemu_plugin_tb_vaddr(tb);
    b->insns = qemu_plugin_tb_n_insns(tb);
    if (b->pc >= KERNEL_HALF) {
        int lo = 0, hi = nsyms - 1;
        while (lo < hi) { int m = (lo + hi + 1) / 2; if (syms[m].addr <= b->pc) lo = m; else hi = m - 1; }
        b->fn = lo;
        b->flags = syms[lo].flags;
        if (b->pc != syms[lo].addr) b->flags &= ~(unsigned)(F_LOCK | F_FINISH | F_START | F_SYSCALL | F_HANDLER);
        for (uint32_t i = 0; (b->flags & F_FINISH) && i < b->insns && i < 2; i++)       /* endbr64; push */
            qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb, i), finish_mem, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W, NULL);
    }
    qemu_plugin_register_vcpu_tb_exec_cb(tb, tb_exec, QEMU_PLUGIN_CB_NO_REGS, b);
}

static void at_exit_cb(qemu_plugin_id_t id, void *u) {
    FILE *f = fopen(out, "w");
    (void)id; (void)u;
    for (int v = 0; v < VCPUS; v++) {
        for (int s = 0; s < STATES; s++) if (cpus[v].total[s]) fprintf(f, "total %s %d %" PRIu64 "\n", state_name[s], v, cpus[v].total[s]);
        if (cpus[v].acquires) fprintf(f, "acquire %d %" PRIu64 "\n", v, cpus[v].acquires);
    }
    for (int i = 0; i < nsyms; i++) {
        uint64_t e = 0, h = 0, o = 0;
        for (int v = 0; v < VCPUS; v++) { e += cpus[v].entries[i]; h += cpus[v].held[i]; o += cpus[v].open[i]; }
        if (e || h || o) fprintf(f, "site %s %" PRId64 " %" PRIu64 " %" PRIu64 "\n", syms[i].name, (int64_t)e, h, o);
    }
    for (int v = 0; v < VCPUS; v++)
        for (int k = 0; k < CELLS; k++)
            for (struct cell *x = cpus[v].cells[k]; x; x = x->next) fprintf(f, "fn %s %s %" PRIu64 "\n", syms[x->site].name, syms[x->fn].name, x->n);
    fclose(f);
    if (segs) fclose(segs);
}

static int starts(const char *s, const char *p) { return !strncmp(s, p, strlen(p)); }

static unsigned flags_of(const char *n) {
    static const struct { const char *name; unsigned f; } t[] = {
        { "bkl_lock", F_LOCK | F_LOCKING }, { "bkl_wait", F_LOCKING }, { "ipi_poll", F_LOCKING }, { "tlb_service", F_LOCKING }, { "lapic_set_tpr", F_LOCKING },
        { "lapic_send_ipi", F_LOCKING }, { "bkl_unlock", F_UNLOCK }, { "scheduler_finish_switch", F_FINISH },
        { "task_start", F_START }, { "page_fault_handler", F_HANDLER }, { "timer_interrupt", F_HANDLER }, { "syscall_entry", F_ENTRY },
        { "do_futex", F_SYSCALL }, { "sc_getpriority", F_SYSCALL | F_MARK } };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if (!strcmp(n, t[i].name)) return t[i].f;
    if (starts(n, "sc_")) return F_SYSCALL | (strlen(n) > 5 && !strcmp(n + strlen(n) - 5, "_fast") ? F_FAST : 0);
    if ((starts(n, "isr") || starts(n, "irq")) && n[3] >= '0' && n[3] <= '9') return F_IRQ;      /* the stubs */
    return 0;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
    const char *symf = NULL;
    char line[256], name[200];
    uint64_t a;
    (void)info;
    for (int i = 0; i < argc; i++) {
        if (starts(argv[i], "out=")) out = strdup(argv[i] + 4);
        if (starts(argv[i], "syms=")) symf = argv[i] + 5;
        if (starts(argv[i], "segs=")) segs = fopen(argv[i] + 5, "w");
    }
    FILE *f = symf ? fopen(symf, "r") : NULL;
    if (!f) { fprintf(stderr, "bklprof: syms=FILE is needed\n"); return -1; }
    syms = calloc(1 << 16, sizeof *syms);
    while (nsyms < (1 << 16) - 1 && fgets(line, sizeof line, f))
        if (sscanf(line, "%" SCNx64 " %199s", &a, name) == 2) {
            syms[nsyms] = (struct sym){ a, strdup(name), flags_of(name) };
            if (syms[nsyms].flags & F_START) newtask = nsyms;
            nsyms++;
        }
    fclose(f);
    for (int v = 0; v < VCPUS; v++) {
        cpus[v].entries = calloc(nsyms, 8); cpus[v].held = calloc(nsyms, 8); cpus[v].open = calloc(nsyms, 8);
        cpus[v].state = OPEN;
        cpus[v].slot = -1;
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit_cb, NULL);
    return 0;
}
