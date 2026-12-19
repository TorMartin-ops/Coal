/* QEMU TCG plugin: instructions executed per translation block, dumped at exit (out=PATH).
 *
 * With syms=FILE ("hexaddr name" per line, sorted: the kernel's text symbols) it also charges every instruction to
 * the kernel entry that was running: the system call (the first sc_* function after syscall_entry), the exception
 * or the interrupt stub that was entered from user mode, or "user". Each entry is split by the process phase it ran
 * in, which follows the fork/exec/exit calls of a shell that runs one command at a time: "sh" (the shell), "forked"
 * (from fork to execve) and "cmd" (from execve to exit; the first execve of the run is init starting that shell and
 * leaves the phase at "sh", so a script that never starts a process is all "sh"). OUT.incl gets "phase entry function instructions" and
 * "phase entry # entries" lines, and one "- blk_rw #before_sync N" line: the disk requests (calls of blk_rw) made before
 * the first sync, fsync or syncfs call, which are the ones a workload without a sync of its own waited for. OUT.user
 * gets "phase pc instructions" for the user-mode blocks, so that the shell's own code can be profiled by function. One CPU
 * only: the state is global. A kernel thread that runs while the process is blocked is charged to the system call the
 * process blocked in. */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "qemu-plugin.h"
QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;
#define KERNEL_HALF 0xffff800000000000ull
enum { F_SYSCALL = 1, F_FORK = 2, F_EXEC = 4, F_EXIT = 8, F_SYNC = 16, F_DISK = 32 };
enum { SH, FORKED, CMD, PHASES };
struct blk { uint64_t pc; uint64_t n; uint32_t insns; int fn; unsigned flags; struct blk *next; uint64_t un[3]; };
struct sym { uint64_t addr; char *name; };
struct cell { uint64_t insns; struct cell *next; int phase, entry, fn; };
static struct blk *all;
static const char *out = "prof.out";
static struct sym *syms;
static int nsyms, user_fn;
static int phase = SH, entry = -1, at_entry, execs;
#define CELLS (1u << 16)
static struct cell *cells[CELLS];
static uint64_t *entries;                                   /* [phase][entry] */
static uint64_t disk_before_sync, synced;                   /* blk_rw calls before the first sync call */

static struct cell *cell(int p, int e, int f) {
    unsigned h = ((unsigned)p * 31u + (unsigned)e) * 2654435761u + (unsigned)f * 40503u;
    struct cell **b = &cells[h % CELLS], *c;
    for (c = *b; c; c = c->next) if (c->phase == p && c->entry == e && c->fn == f) return c;
    c = calloc(1, sizeof *c);
    c->phase = p; c->entry = e; c->fn = f; c->next = *b; *b = c;
    return c;
}

static void tb_exec(unsigned int vcpu, void *u) { ((struct blk *)u)->n++; }

static void tb_exec_incl(unsigned int vcpu, void *u) {
    struct blk *b = u;
    b->n++;
    if (b->flags & F_SYNC) synced = 1;
    if ((b->flags & F_DISK) && !synced) disk_before_sync++;
    if (b->pc < KERNEL_HALF) {
        entry = user_fn;
        b->un[phase]++;
    } else if (entry == user_fn || entry < 0) {             /* user -> kernel: the stub names the entry */
        entry = b->fn;
        at_entry = 1;
        entries[phase * nsyms + entry]++;
    } else if ((b->flags & F_SYSCALL) && at_entry) {        /* the handler the dispatcher chose */
        entries[phase * nsyms + entry]--;
        if (b->flags & F_FORK) phase = FORKED;
        if (b->flags & F_EXEC) phase = execs++ ? CMD : SH;  /* the first execve is init starting the workload's shell */
        entry = b->fn;
        at_entry = 0;
        entries[phase * nsyms + entry]++;
        if (b->flags & F_EXIT) { cell(phase, entry, b->fn)->insns += b->insns; phase = SH; return; }
    }
    cell(phase, entry, b->fn)->insns += b->insns;
}

static void tb_trans(qemu_plugin_id_t id, struct qemu_plugin_tb *tb) {
    struct blk *b = calloc(1, sizeof *b);
    b->pc = qemu_plugin_tb_vaddr(tb); b->insns = qemu_plugin_tb_n_insns(tb); b->next = all; all = b;
    if (!syms) {
        qemu_plugin_register_vcpu_tb_exec_cb(tb, tb_exec, QEMU_PLUGIN_CB_NO_REGS, b);
        return;
    }
    int lo = 0, hi = nsyms - 1;                             /* the last symbol at or below pc */
    b->fn = user_fn;
    if (b->pc >= KERNEL_HALF) {
        while (lo < hi) { int m = (lo + hi + 1) / 2; if (syms[m].addr <= b->pc) lo = m; else hi = m - 1; }
        b->fn = lo;
        const char *n = syms[lo].name;
        if (syms[lo].addr == b->pc && !strcmp(n, "blk_rw")) b->flags = F_DISK;
        if (syms[lo].addr == b->pc && !strncmp(n, "sc_", 3)) {
            b->flags = F_SYSCALL;
            if (!strcmp(n, "sc_fork") || !strcmp(n, "sc_vfork") || !strcmp(n, "sc_clone")) b->flags |= F_FORK;
            if (!strcmp(n, "sc_execve") || !strcmp(n, "sc_execveat")) b->flags |= F_EXEC;
            if (!strcmp(n, "sc_exit") || !strcmp(n, "sc_exit_group")) b->flags |= F_EXIT;
            if (!strcmp(n, "sc_sync") || !strcmp(n, "sc_syncfs") || !strcmp(n, "sc_fsync") || !strcmp(n, "sc_fdatasync")) b->flags |= F_SYNC;
        }
    }
    qemu_plugin_register_vcpu_tb_exec_cb(tb, tb_exec_incl, QEMU_PLUGIN_CB_NO_REGS, b);
}

static void at_exit(qemu_plugin_id_t id, void *p) {
    static const char *const pn[PHASES] = { "sh", "forked", "cmd" };
    FILE *f = fopen(out, "w");
    for (struct blk *b = all; b; b = b->next) if (b->n) fprintf(f, "%" PRIx64 " %" PRIu64 " %u\n", b->pc, b->n, b->insns);
    fclose(f);
    if (!syms) return;
    char path[4096];
    snprintf(path, sizeof path, "%s.incl", out);
    f = fopen(path, "w");
    for (unsigned i = 0; i < CELLS; i++)
        for (struct cell *c = cells[i]; c; c = c->next)
            fprintf(f, "%s %s %s %" PRIu64 "\n", pn[c->phase], syms[c->entry].name, syms[c->fn].name, c->insns);
    for (int p = 0; p < PHASES; p++)
        for (int e = 0; e < nsyms; e++)
            if (entries[p * nsyms + e]) fprintf(f, "%s %s # %" PRIu64 "\n", pn[p], syms[e].name, entries[p * nsyms + e]);
    fprintf(f, "- blk_rw #before_sync %" PRIu64 "\n", disk_before_sync);
    fclose(f);
    snprintf(path, sizeof path, "%s.user", out);            /* "phase pc instructions" of the user-mode blocks */
    f = fopen(path, "w");
    for (struct blk *b = all; b; b = b->next)
        for (int p = 0; p < PHASES && b->pc < KERNEL_HALF; p++)
            if (b->un[p]) fprintf(f, "%s %" PRIx64 " %" PRIu64 "\n", pn[p], b->pc, b->un[p] * b->insns);
    fclose(f);
}

static void load_syms(const char *path) {
    FILE *f = fopen(path, "r");
    char name[256];
    uint64_t a;
    int cap = 0;
    if (!f) { perror(path); exit(1); }
    while (fscanf(f, "%" SCNx64 " %255s", &a, name) == 2) {
        if (nsyms + 2 > cap) syms = realloc(syms, (size_t)(cap = cap ? cap * 2 : 4096) * sizeof *syms);
        syms[nsyms].addr = a; syms[nsyms++].name = strdup(name);
    }
    fclose(f);
    user_fn = nsyms;
    syms[nsyms].addr = 0; syms[nsyms++].name = "[user]";
    entries = calloc((size_t)PHASES * (size_t)nsyms, sizeof *entries);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info, int argc, char **argv) {
    for (int i = 0; i < argc; i++) {
        if (!strncmp(argv[i], "out=", 4)) out = strdup(argv[i] + 4);
        if (!strncmp(argv[i], "syms=", 5)) load_syms(argv[i] + 5);
    }
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
