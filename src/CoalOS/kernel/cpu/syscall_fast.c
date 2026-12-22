/**
 * @file syscall_fast.c
 * @brief System calls that run without the big kernel lock: the table, the entry and the way back (see syscall_fast.h).
 */
#include <kernel/cpu/syscall_fast.h>
#include <kernel/cpu/exception_table.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/cpu/msr.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/syscall.h>
#include <kernel/core/cmdline.h>
#include <kernel/core/log.h>
#include <kernel/debug/lockdep.h>
#include <kernel/debug/racecheck.h>
#include <kernel/lib/string.h>
#include <kernel/memory/paging.h>
#include <kernel/process/process.h>
#include <kernel/sync/bkl.h>

typedef long (*fast_fn_t)(const isr_frame_t *r, struct fast_call *fc);

static const struct { uint16_t nr; const char *name; fast_fn_t fn; } fast_calls[] = {
    { SYS_READ, "read", sc_read_fast },
};

static fast_fn_t g_fast[NR_SYSCALLS];
uint8_t g_syscall_smp;

void syscall_fast_init(void) {
    char list[64], one[8];
    bool some = cmdline_get("coal.bkl", 0, list, sizeof list);

    for (unsigned i = 0; i < sizeof fast_calls / sizeof *fast_calls; i++) {
        size_t n = strlen(fast_calls[i].name);
        bool keep = some && !strcmp(list, "all");

        for (const char *p = list; some && !keep && *p; ) {
            const char *e = p;

            while (*e && *e != ',') e++;
            keep = (size_t)(e - p) == n && !memcmp(p, fast_calls[i].name, n);
            p = *e ? e + 1 : e;
        }
        g_fast[fast_calls[i].nr] = keep ? NULL : fast_calls[i].fn;
    }
    if (cmdline_get("coal.fast1", 0, one, sizeof one) && one[0] == '1') g_syscall_smp = 1;
}

void syscall_fast_stat(uint64_t *done, uint64_t *back) {
    *done = *back = 0;
    for (unsigned i = 0; i < MAX_CPUS; i++) {      /* statistics: each count is one word, of any moment */
        *done += RACE_BENIGN(g_cpus[i].fast_done);
        *back += RACE_BENIGN(g_cpus[i].fast_back);
    }
}

bool syscall_fast_fault(isr_frame_t *frame) {
    uint64_t fixup;

    if (frame->int_no != PF_VECTOR || (frame->cs & 3) || read_cr2() >= USER_SPACE_MAX || !(fixup = find_exception_fixup(frame->rip))) return false;
    frame->rip = fixup;
    return true;
}

/* From syscall_entry, interrupts off, the lock not held. */
int syscall_enter_smp(isr_frame_t *r) {
    fast_fn_t fn = r->rax < NR_SYSCALLS ? g_fast[r->rax] : NULL;
    struct fast_call fc = { NULL };
    long rc = FAST_BACK;

    if (fn) {
        struct percpu *cpu = this_cpu();        /* interrupts stay off: the task stays here */
        pcb_t *p = cpu->current->process;

        cpu->fast = 1;
        rc = fn(r, &fc);
        cpu->fast = 0;
        lockdep_no_locks("the end of a system call without the big kernel lock");
        if (rc == FAST_BACK) cpu->fast_back++; else { cpu->fast_done++; r->rax = (uint64_t)rc; }
        /* The same look as syscall_exit_work(): what arrives after it sends this CPU an interrupt, which is taken in user mode. */
        if (rc != FAST_BACK && !fc.put && !cpu->need_resched && !((p->pending_signals | p->tg->shared_pending) & ~p->sig_blocked)) return SYSCALL_DONE;
    }
    bkl_lock();
    if (fc.put) {                               /* another thread closed the file meanwhile: this was the last reference */
        asm volatile("sti" ::: "memory");
        sys_file_put(fc.put);
        asm volatile("cli" ::: "memory");
    }
    return rc == FAST_BACK ? SYSCALL_LOCKED : SYSCALL_DUE;
}
