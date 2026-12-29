/**
 * Process life cycle: creation, fork, exit, wait, kernel stacks, open files.
 * exec and the user stack live in exec.c, signals in signal.c.
 */
#include <kernel/process/process.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/percpu.h>
#include <kernel/cpu/msr.h>
#define LOG_MODULE "process"
#include <kernel/core/log.h>
#include <kernel/process/fpu.h>
#include <kernel/process/exec.h>
#include <kernel/process/signal.h>
#include <kernel/drivers/wait.h>
#include <kernel/lib/assert.h>
#include <kernel/cpu/gdt.h>
#include <kernel/drivers/display/console_dev.h>
#include <kernel/fs/procfs.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/lib/string.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/shm.h>
#include <kernel/memory/mm.h>
#include <kernel/memory/paging_process.h>
#include <kernel/memory/uaccess.h>
#include <kernel/process/futex.h>
#include <kernel/drivers/timer/timer.h>

#define USER_EFLAGS 0x202                 /* IF set */

/* Kernel stacks: a window (paging.h) of slots, each [guard page][stack pages].
 * The guard page is never mapped. The window's page tables exist from boot
 * and are shared by every address space. */
#define KSTACK_VA_START KERNEL_STACK_VADDR_START
#define KSTACK_VA_END   KERNEL_STACK_VADDR_END
#define KSTACK_SLOT     ((KSTACK_PAGES + 1) * PAGE_SIZE)
#define KSTACK_SLOTS    ((KSTACK_VA_END - KSTACK_VA_START) / KSTACK_SLOT)

/* One bit per slot of the window: set while a thread owns it. A bounded free list lost every slot freed beyond its
 * capacity for good, so a guest that had created some hundreds of threads thousands of times ran out of window. */
static uint64_t kstack_used[(KSTACK_SLOTS + 63) / 64];
static unsigned kstack_hint;                  /* no slot below this one is free */
static unsigned kstack_high;                  /* one past the highest slot ever handed out */

/** For /proc/meminfo: the slots the window has ever needed at once (a leak shows as growth) and its size. */
void process_kstack_slots(unsigned *high, unsigned *total) {
    *high = kstack_high;
    *total = (unsigned)KSTACK_SLOTS;
}

static uintptr_t kstack_take(void) {          /* caller has interrupts off */
    for (unsigned i = kstack_hint; i < KSTACK_SLOTS; i++) {
        if (kstack_used[i / 64] == ~0ull) { i |= 63; continue; }
        if (kstack_used[i / 64] & (1ull << (i % 64))) continue;
        kstack_used[i / 64] |= 1ull << (i % 64);
        kstack_hint = i + 1;
        if (kstack_hint > kstack_high) kstack_high = kstack_hint;
        return KSTACK_VA_START + (uintptr_t)i * KSTACK_SLOT;
    }
    return 0;
}

static void kstack_give(uintptr_t va) {       /* caller has interrupts off */
    unsigned i = (unsigned)((va - KSTACK_VA_START) / KSTACK_SLOT);

    KERNEL_ASSERT(kstack_used[i / 64] & (1ull << (i % 64)), "kernel stack freed twice");
    kstack_used[i / 64] &= ~(1ull << (i % 64));
    if (i < kstack_hint) kstack_hint = i;
}

static spinlock_t g_tasklist;             /* protects the lists below and the links of every group */
static pcb_t     *g_all;                  /* every live thread */
static pcb_t     *g_dead;                 /* exited threads whose stack is still to be freed */
static tgroup_t  *g_groups;               /* every group, zombies included */
static tgroup_t  *g_dead_groups;          /* zombie groups nobody waits for */
static uint32_t   g_next_pid = 1;

#define IRQS_OFF(flags) ((flags) & ~(uintptr_t)0x200)     /* RFLAGS with IF cleared */

uintptr_t tasklist_lock(void) { return spinlock_acquire_irqsave(&g_tasklist); }
void tasklist_unlock(uintptr_t flags) { spinlock_release_irqrestore(&g_tasklist, flags); }

/* Drops the tasklist lock but keeps interrupts off, so a sleeper can enqueue itself before a wake-up can run. */
static void tasklist_unlock_irqs_off(uintptr_t flags) { spinlock_release_irqrestore(&g_tasklist, IRQS_OFF(flags)); }

pcb_t *get_current_process(void) {
    tcb_t *t = get_current_task();
    return (t && t->process->pid) ? t->process : NULL;   /* pid 0 is the idle task */
}

/* ---- kernel stacks -------------------------------------------------- */

static bool kstack_alloc(pcb_t *p) {
    void *kpd = (void *)g_kernel_page_directory_phys;
    uintptr_t va, flags = local_irq_save();

    va = kstack_take();
    local_irq_restore(flags);
    if (!va) return false;

    for (int i = 0; i < KSTACK_PAGES; i++) {
        uintptr_t f = frame_alloc();

        if (f && paging_map_single_4k(kpd, va + PAGE_SIZE * (i + 1), f, PTE_KERNEL_DATA_FLAGS)) {
            put_frame(f);
            f = 0;
        }
        if (!f) {
            if (i) paging_unmap_range(kpd, va + PAGE_SIZE, i * PAGE_SIZE);   /* drops the frames */
            flags = local_irq_save();
            kstack_give(va);
            local_irq_restore(flags);
            return false;
        }
    }
    for (int i = 0; i < KSTACK_PAGES; i++) {            /* the mapping just made must be there */
        pte_t *pte = paging_pte(kpd, va + PAGE_SIZE * (i + 1), false);

        KERNEL_ASSERT(pte && (*pte & PAGE_PRESENT), "new kernel stack page not mapped");
    }
    p->kernel_stack_vaddr_top = (void *)(va + KSTACK_SLOT);
    return true;
}

static void kstack_free_pages(pcb_t *p) {
    void *kpd = (void *)g_kernel_page_directory_phys;
    uintptr_t va = (uintptr_t)p->kernel_stack_vaddr_top - KSTACK_SLOT, flags;

    if (!p->kernel_stack_vaddr_top) return;
    paging_unmap_range(kpd, va + PAGE_SIZE, KSTACK_PAGES * PAGE_SIZE);   /* drops the frames */
    flags = local_irq_save();
    kstack_give(va);
    local_irq_restore(flags);
    p->kernel_stack_vaddr_top = NULL;
}

/** Makes p runnable from a user frame already placed at the top of its kernel stack. */
void process_set_entry_frame(pcb_t *p) {
    p->task.context = scheduler_make_context(user_regs_of(p), ret_from_fork, 0x2);
}

void process_init_user_frame(isr_frame_t *f, uintptr_t entry, uintptr_t sp) {
    memset(f, 0, sizeof(*f));
    f->cs = GDT_USER_CODE_SELECTOR;
    f->ss = GDT_USER_DATA_SELECTOR;
    f->rip = entry;
    f->rsp = sp;
    f->rflags = USER_EFLAGS;
}

/* ---- lookup ---------------------------------------------------------------- */

/* A number is free when no thread has it as its id and no group (zombies too) has it as its tgid. */
static uint32_t alloc_pid_locked(void) {
    for (unsigned tries = 0; tries < 32768; tries++) {      /* one full lap of the number space, then give up */
        uint32_t pid = g_next_pid++;
        if (g_next_pid > 32767) g_next_pid = 2;
        pcb_t *p = g_all;
        while (p && p->pid != pid) p = p->all_next;
        tgroup_t *g = g_groups;
        while (g && g->tgid != pid) g = g->all_next;
        if (!p && !g) return pid;
    }
    return 0;                                               /* every number is taken: the caller fails with EAGAIN */
}

pcb_t *process_find(uint32_t tid) {
    pcb_t *p = g_all;
    while (p && p->pid != tid) p = p->all_next;
    return p;
}

tgroup_t *tg_find(uint32_t tgid) {
    tgroup_t *g = g_groups;
    while (g && g->tgid != tgid) g = g->all_next;
    return g;
}

pcb_t *process_all(void) { return g_all; }
tgroup_t *tg_all(void) { return g_groups; }

/* ---- state shared through clone flags ------------------------------------------ */

static struct sighand *sighand_dup(const struct sighand *src) {
    struct sighand *h = kmalloc(sizeof(*h));

    if (!h) return NULL;
    if (src) {                          /* entry by entry what signal_action_set() writes: no half-written action reaches the copy */
        uintptr_t flags = local_irq_save();

        *h = *src;
        local_irq_restore(flags);
    } else {
        memset(h, 0, sizeof(*h));
    }
    h->refs = 1;
    return h;
}

void sighand_put(struct sighand *h) {
    if (h && __atomic_fetch_sub(&h->refs, 1, __ATOMIC_ACQ_REL) == 1) kfree(h);
}

static struct fs_info *fs_dup(const struct fs_info *src) {
    struct fs_info *fs = kmalloc(sizeof(*fs));

    if (!fs) return NULL;
    memset(fs, 0, sizeof(*fs));
    if (src) { fs->cwd = src->cwd; fs->umask = src->umask; }
    else { fs->umask = 022; if (vfs_root.mnt) fs->cwd = vfs_root; }
    path_get(&fs->cwd);
    fs->refs = 1;
    return fs;
}

void fs_put(struct fs_info *fs) {
    if (fs && __atomic_fetch_sub(&fs->refs, 1, __ATOMIC_ACQ_REL) == 1) {
        path_put(&fs->cwd);
        kfree(fs);
    }
}

/** stdin, stdout and stderr share one open file on /dev/console. */
static void files_init_std(struct files_struct *files) {
    sys_file_t *sf = kmalloc(sizeof(*sf));

    if (!sf) return;
    memset(sf, 0, sizeof(*sf));
    sf->flags = O_RDWR;
    sf->vfs_file = create_console_file(O_RDWR);
    if (!sf->vfs_file) { kfree(sf); return; }
    sf->dups = 2;
    files->fd[0] = files->fd[1] = files->fd[2] = sf;
    files->next = 3;
}

/* ---- creation ------------------------------------------------------------ */

static pcb_t *pcb_new(void) {
    pcb_t *p;

    /* Exited threads keep their kernel stack until someone reaps them. The idle loop does, but a machine that never goes
     * idle (a busy build, a thread stress) would collect them without limit and run out of the stack window: whoever
     * needs a new stack pays for the old ones. The dead threads have left their stacks (they switched away with
     * interrupts off). */
    process_reap_orphans();
    p = kmalloc(sizeof(*p));

    if (!p) return NULL;
    memset(p, 0, sizeof(*p));
    p->task.process = p;
    if (!kstack_alloc(p)) { kfree(p); return NULL; }
    cred_init(p);                                   /* a fork replaces it with the parent's */
    return p;
}

static void alarm_expired(struct ktimer *t);

static tgroup_t *tg_new(void) {
    tgroup_t *tg = kmalloc(sizeof(*tg));

    if (!tg) return NULL;
    memset(tg, 0, sizeof(*tg));
    rlimit_init(tg);
    tg->itimer_real.fn = alarm_expired;
    return tg;
}

uint32_t g_forks;                                   /* processes and threads made since boot; tasklist lock */

/** Gives p its id and links it in: as the first thread of the new group tg, or as one more thread of an existing group.
 *  parent is the group that will wait for a new group (NULL: nobody). */
static bool pcb_publish(pcb_t *p, tgroup_t *tg, tgroup_t *parent, bool new_group) {
    uintptr_t flags = tasklist_lock();

    p->pid = alloc_pid_locked();
    if (!p->pid) { tasklist_unlock(flags); return false; }
    g_forks++;
    p->tg = tg;
    p->all_next = g_all;
    g_all = p;
    if (new_group) {
        tg->tgid = p->pid;
        tg->all_next = g_groups;
        g_groups = tg;
        if (parent) {
            tg->parent = parent;
            tg->pgid = parent->pgid;
            tg->sid = parent->sid;
            tg->sibling = parent->children;
            parent->children = tg;
        } else {
            tg->pgid = tg->sid = tg->tgid;
        }
        tg->threads = p;
    } else {
        pcb_t **pp = &tg->threads;
        while (*pp) pp = &(*pp)->thread_next;     /* the leader stays first */
        *pp = p;
    }
    tg->nr_live++;
    tasklist_unlock(flags);
    return true;
}

/** Final release of a thread that has fully stopped running. */
static void pcb_free(pcb_t *p) {
    fpu_release(p);
    kstack_free_pages(p);
    cred_groups_put(p->groups);
    kfree(p);
}

static void tg_unlink_all(tgroup_t *tg) {
    for (tgroup_t **pp = &g_groups; *pp; pp = &(*pp)->all_next)
        if (*pp == tg) { *pp = tg->all_next; break; }
}

void process_reap_orphans(void) {
    for (;;) {
        uintptr_t flags = tasklist_lock();
        pcb_t **pp = &g_dead, *p;
        tgroup_t *g = g_dead_groups;

        while (*pp && __atomic_load_n(&(*pp)->task.on_cpu, __ATOMIC_ACQUIRE)) pp = &(*pp)->dead_next;   /* its stack is still in use */
        p = *pp;
        if (p) *pp = p->dead_next;
        else if (g) { g_dead_groups = g->dead_next; tg_unlink_all(g); }
        tasklist_unlock(flags);
        if (p) pcb_free(p);
        else if (g) kfree(g);
        else return;
    }
}

pcb_t *create_user_process(const char *path) {
    exec_args_t args;                               /* argv is the path alone, the environment is empty */
    exec_image_t img;
    pcb_t *p = pcb_new();
    tgroup_t *tg = tg_new();

    exec_args_init(&args);
    if (!p || !tg) goto fail;
    p->sighand = sighand_dup(NULL);
    p->files = files_new();
    p->fs = fs_dup(NULL);
    if (!p->sighand || !p->files || !p->fs || exec_args_add(&args, path, false) != 0 ||
        exec_build_image(path, &args, &img) != 0) goto fail;
    p->mm = img.mm;
    p->page_directory_phys = img.mm->pgd_phys;
    p->tg = tg;                                     /* exec_set_name() records argv there */
    exec_set_name(p, path, &args);
    exec_args_free(&args);
    files_init_std(p->files);
    process_init_user_frame(user_regs_of(p), img.entry, img.sp);
    process_set_entry_frame(p);
    if (!pcb_publish(p, tg, NULL, true)) goto fail;
    return p;
fail:
    exec_args_free(&args);
    if (p) { sighand_put(p->sighand); files_put(p->files); fs_put(p->fs); kstack_free_pages(p); kfree(p); }
    kfree(tg);
    return NULL;
}

pcb_t *process_spawn_kernel(const char *name, void (*entry)(void)) {
    pcb_t *p = pcb_new();
    tgroup_t *tg = tg_new();

    if (!p || !tg) { if (p) { kstack_free_pages(p); kfree(p); } kfree(tg); return NULL; }
    p->sighand = sighand_dup(NULL);
    p->files = files_new();
    p->fs = fs_dup(NULL);
    strncpy(p->name, name, sizeof(p->name) - 1);
    p->task.context = scheduler_make_context(p->kernel_stack_vaddr_top, entry, 0x202);
    if (!pcb_publish(p, tg, NULL, true)) { sighand_put(p->sighand); files_put(p->files); fs_put(p->fs); kstack_free_pages(p); kfree(p); kfree(tg); return NULL; }
    scheduler_add_task(p);
    return p;
}

/* CLONE_VFORK: the parent sleeps until the child has its own address space or is gone. */
static void vfork_release(pcb_t *child) {
    pcb_t *parent = child->vfork_parent;

    if (!parent) return;
    uintptr_t flags = local_irq_save();
    child->vfork_parent = NULL;
    parent->vfork_pending = false;
    drv_wake_queue(&parent->vfork_wait);
    local_irq_restore(flags);
}

void process_vfork_release(pcb_t *p) { vfork_release(p); }

static long clone_check(const struct clone_args *a) {
    uint64_t fl = a->flags;
    const uint64_t known = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_PTRACE | CLONE_VFORK | CLONE_PARENT |
                           CLONE_THREAD | CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID |
                           CLONE_DETACHED | CLONE_UNTRACED | CLONE_CHILD_SETTID | CLONE_IO;

    if (fl & ~known) return -EINVAL;
    if ((fl & CLONE_THREAD) && !(fl & CLONE_SIGHAND)) return -EINVAL;
    if ((fl & CLONE_SIGHAND) && !(fl & CLONE_VM)) return -EINVAL;
    if ((fl & CLONE_THREAD) && (fl & CLONE_PARENT)) return -EINVAL;
    if (a->exit_signal > NSIG) return -EINVAL;
    if ((fl & CLONE_SETTLS) && a->tls >= USER_SPACE_MAX) return -EPERM;       /* a non-canonical FS base faults when it is loaded */
    if ((fl & CLONE_PARENT_SETTID) && !access_ok(VERIFY_WRITE, (void *)a->parent_tid, 4)) return -EFAULT;
    if ((fl & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) && !access_ok(VERIFY_WRITE, (void *)a->child_tid, 4)) return -EFAULT;
    return 0;
}

long process_clone(const struct clone_args *a, const isr_frame_t *regs) {
    pcb_t *parent = get_current_process(), *child;
    uint64_t fl = a->flags;
    tgroup_t *tg = NULL;
    long err = clone_check(a);

    if (err) return err;
    if (!parent || !parent->mm) return -ESRCH;
    if (!rlimit_fork_allowed(parent)) return -EAGAIN;
    child = pcb_new();
    if (!child) return -EAGAIN;

    err = -ENOMEM;
    if (fl & CLONE_VM) { mm_get(parent->mm); child->mm = parent->mm; }
    else child->mm = dup_mm(parent->mm);
    if (!child->mm) goto fail;
    child->page_directory_phys = child->mm->pgd_phys;
    child->files = (fl & CLONE_FILES) ? files_get(parent->files) : files_copy(parent->files);
    if (fl & CLONE_SIGHAND) { __atomic_fetch_add(&parent->sighand->refs, 1, __ATOMIC_ACQ_REL); child->sighand = parent->sighand; }
    else child->sighand = sighand_dup(parent->sighand);
    if (fl & CLONE_FS) { __atomic_fetch_add(&parent->fs->refs, 1, __ATOMIC_ACQ_REL); child->fs = parent->fs; }
    else child->fs = fs_dup(parent->fs);
    if (!child->files || !child->sighand || !child->fs) goto fail;
    if (!(fl & CLONE_THREAD)) {
        tg = tg_new();
        if (!tg) goto fail;
        rlimit_fork(tg, parent->tg);
        tg->exit_signal = a->exit_signal;
        memcpy(tg->cmdline, parent->tg->cmdline, sizeof(tg->cmdline));
        tg->cmdline_len = parent->tg->cmdline_len;
        memcpy(tg->exe, parent->tg->exe, sizeof(tg->exe));
    }

    memcpy(child->name, parent->name, sizeof(child->name));
    cred_fork(child, parent);
    child->no_new_privs = parent->no_new_privs;
    child->task.nice = parent->task.nice;
    uint64_t pfs = parent->fs_base, pgs = parent->gs_base;
    if (parent == get_current_process()) {          /* the process copy is as old as the last switch: user code may have written its own bases */
        uintptr_t irqf = local_irq_save();
        cpu_get_user_bases(&pfs, &pgs);
        local_irq_restore(irqf);
    }
    child->fs_base = (fl & CLONE_SETTLS) ? a->tls : pfs;
    child->gs_base = pgs;
    if (!(fl & CLONE_VM)) {                         /* a shared address space makes the parent's alternate stack meaningless */
        child->sigaltstack_sp = parent->sigaltstack_sp;
        child->sigaltstack_size = parent->sigaltstack_size;
    }
    child->sig_blocked = parent->sig_blocked;
    child->robust_list = 0;
    if (fl & CLONE_CHILD_CLEARTID) child->clear_child_tid = a->child_tid;
    fpu_fork(child, parent);
#ifdef COAL_DEBUG_KERNEL
    {                                                   /* diagnostics for a lost kernel stack mapping */
        uintptr_t a = (uintptr_t)user_regs_of(child);
        pte_t *k = paging_pte((void *)g_kernel_page_directory_phys, a, false);
        pte_t *c = paging_pte((void *)(uintptr_t)read_cr3(), a, false);

        if (!k || !(*k & PAGE_PRESENT) || !c || !(*c & PAGE_PRESENT))
            LOG_ERROR("kstack %lx lost: kernel pte %lx, current pte %lx, cr3 %lx kpd %lx", (unsigned long)a, k ? (unsigned long)*k : 0ul,
                      c ? (unsigned long)*c : 0ul, (unsigned long)read_cr3(), (unsigned long)g_kernel_page_directory_phys);
    }
#endif
    *user_regs_of(child) = *regs;
    user_regs_of(child)->rax = 0;
    if (a->stack) user_regs_of(child)->rsp = a->stack;
    process_set_entry_frame(child);

    uintptr_t irq = tasklist_lock();                /* a group that is dying takes no new threads */
    bool dying = (fl & CLONE_THREAD) && parent->tg->group_exit;
    tasklist_unlock(irq);
    if (dying) { err = -EAGAIN; goto fail; }
    if (fl & CLONE_VFORK) { child->vfork_parent = parent; parent->vfork_pending = true; }
    if (!pcb_publish(child, (fl & CLONE_THREAD) ? parent->tg : tg, (fl & CLONE_PARENT) ? parent->tg->parent : parent->tg,
                     !(fl & CLONE_THREAD))) {
        if (fl & CLONE_VFORK) child->vfork_parent = NULL;
        err = -EAGAIN;
        goto fail;
    }
    int32_t tid = (int32_t)child->pid;              /* read now: once the child is added it can run on another CPU, exit and be freed */
    {
        if (fl & CLONE_PARENT_SETTID) copy_to_user((void *)a->parent_tid, &tid, sizeof(tid));
        if (fl & CLONE_CHILD_SETTID) mm_poke(child->mm, a->child_tid, &tid, sizeof(tid));
    }
    scheduler_add_task(child);
    if (fl & CLONE_VFORK) {                         /* the child may already be done: the flag says */
        uintptr_t f = local_irq_save();
        while (parent->vfork_pending) drv_wait_uninterruptible(&parent->vfork_wait);
        local_irq_restore(f);
    }
    return tid;

fail:
    parent->vfork_pending = false;
    kfree(tg);
    cred_groups_put(child->groups);
    if (child->files) files_put(child->files);
    if (child->sighand) sighand_put(child->sighand);
    if (child->fs) fs_put(child->fs);
    if (child->mm) mm_put(child->mm);
    child->mm = NULL;
    fpu_release(child);
    kstack_free_pages(child);
    kfree(child);
    return err;
}

/* ---- exit / wait ----------------------------------------------------------- */

/* Every other thread of the group will die at its next return to user mode. tasklist lock held. */
static void kill_other_threads(tgroup_t *tg, pcb_t *except, bool quietly) {
    for (pcb_t *t = tg->threads; t; t = t->thread_next) {
        if (t == except) continue;
        t->exec_kill |= quietly;
        __atomic_fetch_or(&t->pending_signals, SIGBIT(SIGKILL), __ATOMIC_ACQ_REL);
        scheduler_wake(&t->task);
    }
}

/* The last thread is gone: reparent the children, tell the parent. tasklist lock held. */
static void tg_finish(tgroup_t *tg) {
    tgroup_t *init = tg_find(1), *c;

    if (init == tg) init = NULL;
    for (c = tg->children; c; ) {                   /* orphans go to init, or to nobody */
        tgroup_t *next = c->sibling;
        c->parent = init;
        c->sibling = init ? init->children : NULL;
        if (init) init->children = c;
        if (c->pdeath_sig) signal_send_group_locked(c, c->pdeath_sig);
        if (c->zombie) {
            if (!init) { c->dead_next = g_dead_groups; g_dead_groups = c; }
            else drv_wake_queue(&init->child_wait);
        }
        c = next;
    }
    tg->children = NULL;
    timer_del(&tg->itimer_real);
    tg->zombie = true;
    if (tg->parent) {
        rlimit_exit(tg);
        if (tg->exit_signal) signal_send_group_locked(tg->parent, (int)tg->exit_signal);
        drv_wake_queue(&tg->parent->child_wait);
    } else {
        tg->dead_next = g_dead_groups;
        g_dead_groups = tg;
    }
}

static void do_exit(int status, bool group) {
    pcb_t *me = get_current_process();
    tgroup_t *tg;

    if (!me) KERNEL_PANIC_HALT("exit without a current process");
    tg = me->tg;
    me->exiting = true;
    uintptr_t irq = tasklist_lock();
    if (group || tg->nr_live == 1) {                // the last thread to leave decides the status of the group
        if (!tg->group_exit) {
            tg->group_exit = true;
            tg->exit_status = status;
            kill_other_threads(tg, me, false);
        }
    }
    tasklist_unlock(irq);

    irq = local_irq_save();
    drv_wait_cancel(&me->task);           /* a signal can kill a task that still sits on a wait queue */
    local_irq_restore(irq);
    futex_exit(me);                       /* robust mutexes, CLONE_CHILD_CLEARTID: while the address space is still there */
    files_put(me->files);
    me->files = NULL;
    fs_put(me->fs);
    me->fs = NULL;
    exec_release_mm(me);                  /* leaves the kernel page directory loaded */
    shm_reap();
    mc_close_unlinked();                  /* a deleted program or mapped file this was the last user of: free before the parent hears */
    vfork_release(me);

    asm volatile("cli");
    irq = tasklist_lock();
    for (pcb_t **pp = &tg->threads; *pp; pp = &(*pp)->thread_next)
        if (*pp == me) { *pp = me->thread_next; break; }
    for (pcb_t **pp = &g_all; *pp; pp = &(*pp)->all_next)
        if (*pp == me) { *pp = me->all_next; break; }
    if (--tg->nr_live == 0) { memcpy(tg->name, me->name, sizeof(tg->name)); tg_finish(tg); }
    else drv_wake_queue(&tg->child_wait); // an execve in another thread waits for the others to go
    me->tg = NULL;
    me->dead_next = g_dead;
    g_dead = me;
    tasklist_unlock(irq);
    sighand_put(me->sighand);
    scheduler_exit_current();
}

void process_exit(int status) { do_exit(status, true); __builtin_unreachable(); }
void thread_exit(int status) { do_exit(status, false); __builtin_unreachable(); }

static bool wait_matches(const tgroup_t *me, const tgroup_t *c, int pid) {
    if (pid > 0) return c->tgid == (uint32_t)pid;
    if (pid == -1) return true;
    if (pid == 0) return c->pgid == me->pgid;
    return c->pgid == 0u - (uint32_t)pid;
}

int process_waitpid(int pid, int *status, int options) {
    pcb_t *me = get_current_process();
    tgroup_t *tg;

    if (!me) return -ESRCH;
    tg = me->tg;
    if (options & ~WNOHANG) return -EINVAL;
    for (;;) {
        uintptr_t flags = tasklist_lock();
        tgroup_t *zombie = NULL;
        bool have_child = false;

        for (tgroup_t *c = tg->children; c; c = c->sibling) {
            if (!wait_matches(tg, c, pid)) continue;
            have_child = true;
            if (c->zombie) { zombie = c; break; }
        }
        if (zombie) {
            tgroup_t **pp = &tg->children;
            while (*pp != zombie) pp = &(*pp)->sibling;
            *pp = zombie->sibling;
            tg_unlink_all(zombie);
            tasklist_unlock(flags);
            if (status) *status = zombie->exit_status;
            pid = (int)zombie->tgid;
            kfree(zombie);
            return pid;
        }
        if (!have_child || (options & WNOHANG)) {
            tasklist_unlock(flags);
            return have_child ? 0 : -ECHILD;
        }
        if (signal_pending()) {
            tasklist_unlock(flags);
            return -EINTR;
        }
        tasklist_unlock_irqs_off(flags);
        int rc = drv_wait(&tg->child_wait);         /* a child that finishes between the scan and here wakes us */
        local_irq_restore(flags);
        if (rc) return rc;
    }
}

/* ---- execve in a thread group --------------------------------------------------------- */

int process_de_thread(pcb_t *me) {
    tgroup_t *tg = me->tg;
    uintptr_t flags = tasklist_lock();

    if (tg->group_exit) { tasklist_unlock(flags); return -EAGAIN; }
    kill_other_threads(tg, me, true);
    while (tg->nr_live > 1) {
        tasklist_unlock_irqs_off(flags);
        drv_wait_uninterruptible(&tg->child_wait);
        (void)tasklist_lock();                      /* interrupts are still off, flags keeps the caller's state */
    }
    me->pid = tg->tgid;                             /* the thread that execs takes over the leader's id */
    tasklist_unlock(flags);

    /* What was shared with another process (not thread) by clone flags becomes private now. */
    if (me->files->refs > 1) {
        struct files_struct *f = files_copy(me->files);
        if (!f) return -ENOMEM;
        files_put(me->files);
        me->files = f;
    }
    if (me->sighand->refs > 1) {
        struct sighand *h = sighand_dup(me->sighand);
        if (!h) return -ENOMEM;
        sighand_put(me->sighand);
        me->sighand = h;
    }
    if (me->fs->refs > 1) {
        struct fs_info *fs = fs_dup(me->fs);
        if (!fs) return -ENOMEM;
        fs_put(me->fs);
        me->fs = fs;
    }
    return 0;
}

/* ---- sessions and groups --------------------------------------------------- */

/* A process that leads a group cannot start a session: the group and the session would share an id. */
int process_setsid(pcb_t *p) {
    tgroup_t *tg = p->tg;
    int rc = 0;

    uintptr_t flags = tasklist_lock();
    for (tgroup_t *g = tg_all(); g; g = g->all_next)
        if (g->pgid == tg->tgid) { rc = -EPERM; break; }
    if (!rc) rc = (int)(tg->sid = tg->pgid = tg->tgid);
    tasklist_unlock(flags);
    return rc;
}

/* setpgid(2) with the tasklist lock held: `me` moves t (itself or a child that has not run execve) into group pgid. */
int process_setpgid(tgroup_t *me, tgroup_t *t, uint32_t pgid) {
    if (t != me) {
        if (t->sid != me->sid) return -EPERM;
        if (t->execed) return -EACCES;
    }
    if (t->sid == t->tgid) return -EPERM;                           /* a session leader keeps its group */
    if (pgid != t->tgid) {                                          /* an existing group of the same session */
        tgroup_t *g = tg_all();

        while (g && g->pgid != pgid) g = g->all_next;
        if (!g || g->sid != me->sid) return -EPERM;
    }
    t->pgid = pgid;
    return 0;
}

/* ---- alarm and setitimer ------------------------------------------------------ */

static void alarm_expired(struct ktimer *t) {
    tgroup_t *tg = container_of(t, tgroup_t, itimer_real);

    uintptr_t flags = tasklist_lock();
    signal_send_group_locked(tg, SIGALRM);
    tasklist_unlock(flags);
    if (tg->itimer_interval_ns) timer_add(t, (uint32_t)((tg->itimer_interval_ns + 999999) / 1000000));
}

/* ---- /proc support ---------------------------------------------------------- */

int proc_info_get(uint32_t pid, proc_info_t *out) {
    uintptr_t flags = tasklist_lock();
    tgroup_t *tg = tg_find(pid);
    pcb_t *t = tg ? tg->threads : process_find(pid);     /* /proc/<tid> works for threads too */

    if (!tg && t) tg = t->tg;
    if (!tg || !pid) { tasklist_unlock(flags); return -ESRCH; }
    memset(out, 0, sizeof(*out));
    out->pid = pid;
    out->tgid = tg->tgid;
    out->ppid = tg->parent ? tg->parent->tgid : 0;
    out->pgid = tg->pgid;
    out->sid = tg->sid;
    out->nthreads = tg->nr_live;
    out->state = tg->zombie ? 'Z' : !t ? 'S' : t->task.state == TASK_RUNNING || t->task.state == TASK_READY ? 'R' : 'S';
    if (t) {
        memcpy(out->uid, t->uid, sizeof(out->uid));
        memcpy(out->gid, t->gid, sizeof(out->gid));
        out->caps = t->caps;
        out->no_new_privs = t->no_new_privs;
        if (t->groups) {
            out->ngroups = MIN(t->groups->n, PROC_INFO_GROUPS);
            memcpy(out->groups, t->groups->gid, out->ngroups * sizeof(uint32_t));
        }
        memcpy(out->name, t->name, sizeof(out->name));
    } else {
        memcpy(out->name, tg->name, sizeof(out->name));
    }
    memcpy(out->cmdline, tg->cmdline, sizeof(out->cmdline));
    out->cmdline_len = tg->cmdline_len;
    memcpy(out->exe, tg->exe, sizeof(out->exe));
    out->rl_hits = tg->rl_hits;
    tasklist_unlock(flags);
    return 0;
}

int proc_info_list(uint32_t *pids, int max) {
    uintptr_t flags = tasklist_lock();
    int n = 0;

    for (tgroup_t *g = g_groups; g && n < max; g = g->all_next)
        pids[n++] = g->tgid;
    tasklist_unlock(flags);
    return n;
}

int proc_info_tasks(uint32_t pid, uint32_t *tids, int max) {
    uintptr_t flags = tasklist_lock();
    tgroup_t *tg = tg_find(pid);
    int n = 0;

    if (!tg) { tasklist_unlock(flags); return -ESRCH; }
    for (pcb_t *t = tg->threads; t && n < max; t = t->thread_next)
        tids[n++] = t->pid;
    tasklist_unlock(flags);
    return n;
}
