/**
 * @file mm.c
 * @brief Address spaces: VMA tree, demand paging, copy-on-write, brk/mmap/munmap.
 */

#include <kernel/memory/mm.h>
#include <kernel/process/process.h>
#include <kernel/debug/racecheck.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/shm.h>
#include <kernel/memory/paging_fault.h>
#include <kernel/process/oom.h>
#include <kernel/process/scheduler.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include <kernel/cpu/vdso_abi.h>
#include <libc/stdarg.h>
#include <kernel/drivers/display/terminal.h>

#define FAULT_AROUND 4                  /* pages mapped by one demand-zero fault, at most */

static vma_struct_t *vma_alloc(void) {
    vma_struct_t *v = kmalloc(sizeof(*v));
    if (v)
        memset(v, 0, sizeof(*v));
    return v;
}

/* PROT_NONE mappings stay present but become supervisor-only, so user accesses fault. */
static uint64_t prot_of(uint32_t vm_flags) {
    return PAGE_PRESENT | ((vm_flags & (VM_READ | VM_WRITE | VM_EXEC)) ? PAGE_USER : 0) |
           ((vm_flags & VM_WRITE) ? PAGE_RW : 0) | ((vm_flags & VM_EXEC) ? 0 : PAGE_NX) |
           ((vm_flags & VM_SHARED) ? PAGE_SHARED : 0);
}

static bool user_range_ok(uintptr_t start, uintptr_t end) {
    return start < end && start >= USER_SPACE_MIN && end <= USER_SPACE_MAX;
}

/* --- Tree helpers (mm->lock held) ------------------------------------------ */

static void vma_link(mm_struct_t *mm, vma_struct_t *v) {
    mm_changed(mm);                         /* dup_mm: the parent changed */
    struct rb_node **link = &mm->vma_tree.root;
    struct rb_node *parent = NULL;
    bool left = true;
    while (*link) {
        parent = *link;
        left = v->vm_start < rb_entry(parent, vma_struct_t, rb_node)->vm_start;
        link = left ? &parent->left : &parent->right;
    }
    rb_tree_insert_at(&mm->vma_tree, parent, &v->rb_node, left);
    v->vm_mm = mm;
    mm->map_count++;
}

static void vma_unlink(mm_struct_t *mm, vma_struct_t *v) {
    mm_changed(mm);                         /* dup_mm: the parent changed */
    rb_tree_remove(&mm->vma_tree, &v->rb_node);
    mm->map_count--;
}

static vma_struct_t *overlap(mm_struct_t *mm, uintptr_t start, uintptr_t end) {
    return rbtree_find_overlap(mm->vma_tree.root, start, end);
}

/* Frees a VMA that is no longer in the tree: a file mapping stops counting as a user of its page cache. */
static void vma_free(vma_struct_t *v) {
    if (v->inode) {
        if (v->vm_flags & VM_SYSVSHM) shm_vma_close(v->inode);
        mc_rmap_del(v->inode, v);
        mc_map_put(v->inode);
    }
    kfree(v);
}

/* A copy of a VMA (split) maps the same file once more. */
static void vma_copied(vma_struct_t *v) {
    if (v->inode) {
        if (v->vm_flags & VM_SYSVSHM) shm_vma_open(v->inode);
        mc_map_get(v->inode);
        mc_rmap_add(v->inode, v);
    }
}

static vma_struct_t *insert_locked_file(mm_struct_t *mm, uintptr_t start, uintptr_t end, uint32_t vm_flags,
                                        const struct vm_filemap *fm) {
    if (overlap(mm, start, end))
        return NULL;
    vma_struct_t *v = vma_alloc();
    if (!v)
        return NULL;
    v->vm_start = start;
    v->vm_end = end;
    v->vm_flags = vm_flags;
    v->page_prot = prot_of(vm_flags);
    if (fm) {
        v->inode = fm->inode;
        v->pgoff = fm->pgoff;
        v->name = fm->name;
    }
    vma_link(mm, v);
    if (fm)
        mc_rmap_add(fm->inode, v);
    return v;
}

static vma_struct_t *insert_locked(mm_struct_t *mm, uintptr_t start, uintptr_t end, uint32_t vm_flags) {
    return insert_locked_file(mm, start, end, vm_flags, NULL);
}

/* --- Lifetime ---------------------------------------------------------------- */

mm_struct_t *create_mm(void *pgd_phys) {
    mm_struct_t *mm = kmalloc(sizeof(*mm));
    if (!mm)
        return NULL;
    memset(mm, 0, sizeof(*mm));
    mm->pgd_phys = pgd_phys;
    mm->users = 1;
    rb_tree_init(&mm->vma_tree);
    spinlock_init(&mm->lock);
    mm->mmap_base = MM_MMAP_BASE;
    return mm;
}

static void free_vma_cb(vma_struct_t *v, void *unused) {
    (void)unused;
    vma_free(v);
}

void destroy_mm(mm_struct_t *mm) {
    if (!mm)
        return;
    rbtree_postorder_traverse(mm->vma_tree.root, free_vma_cb, NULL);
    paging_free_user_space(mm->pgd_phys);
    kfree(mm);
}

vma_struct_t *insert_vma(mm_struct_t *mm, uintptr_t start, uintptr_t end, uint32_t vm_flags) {
    if (!mm || ((start | end) & PAGING_OFFSET_MASK) || !user_range_ok(start, end))
        return NULL;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = insert_locked(mm, start, end, vm_flags);
    spinlock_release_irqrestore(&mm->lock, flags);
    return v;
}

size_t mm_total_vm(mm_struct_t *mm) {
    size_t total = 0;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {
        vma_struct_t *v = rb_entry(n, vma_struct_t, rb_node);
        total += v->vm_end - v->vm_start;
    }
    spinlock_release_irqrestore(&mm->lock, flags);
    return total;
}

/* Shared pages must exist before the fork so that both sides see the same frame. */
static bool populate_shared(mm_struct_t *mm) {
    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {
        vma_struct_t *v = rb_entry(n, vma_struct_t, rb_node);
        if (!(v->vm_flags & VM_SHARED) || (v->vm_flags & VM_FILEMAP))      /* file pages are in the page cache */
            continue;
        for (uintptr_t a = v->vm_start; a < v->vm_end; a += PAGE_SIZE) {
            pte_t *pte = paging_pte(mm->pgd_phys, a, true);
            if (!pte)
                return false;
            if (*pte & PAGE_PRESENT)
                continue;
            uintptr_t frame = frame_alloc_user_zeroed();
            if (!frame)
                return false;
            *pte = frame | v->page_prot;
        }
    }
    return true;
}

/* The page-table copy of fork runs under the parent's mm->lock with interrupts off: tens of milliseconds for a big process on the
 * debug kernel, with no task switch possible (sched_fair's 100 ms windows). clone_yield() is called every 64 entries: once the lock
 * has been held for CLONE_SLICE_NS it opens a window (parent TLBs flushed, lock dropped, interrupts on, schedule() if a switch is
 * due) and takes the lock back.
 * - If the parent changed meanwhile (mm_changed(): VMAs, rights, unmapped pages or tables, a grown stack), the half-built copy is
 *   abandoned (freed outside the lock) and the copy starts again: the copy never follows a page table that was freed, and its
 *   PTEs match the VMAs copied at the end.
 * - A write fault of another thread in a window at an address the copy has passed (below mm->copy_cursor: a copy-on-write page
 *   now, or one not present) counts as a change: the copy starts again. The thread goes on; whatever it writes later to pages the
 *   copy has not reached would reach the child without this write, so that copy would not be the memory of one moment (each
 *   thread's writes seen up to a point, as fork on Linux gives, where faults wait for mmap_lock). Letting the write count as no
 *   change broke this: glibc's child walked a list of thread stacks linked from two moments, a cycle, and spun forever
 *   (futex_fork_glibc). Waiting for the end of the copy instead starved a thread that writes its .bss (copied first) behind
 *   the forks of a big parent (sched_fair_big). Faults above the cursor, and read faults, are no change: the copy takes those
 *   pages as it finds them.
 * - The flush before the window: PTEs already made copy-on-write must not stay writable in a TLB while other code runs (before,
 *   the flush came only at the end, with no window).
 * - Forks of the same parent take turns (fork_lock below), so they do not abandon each other's copy.
 * After CLONE_RESTARTS abandoned copies the copy runs without windows, as before. */
#define CLONE_SLICE_NS  2000000ull
#define CLONE_RESTARTS  4

uint64_t g_mm_clone_windows, g_mm_clone_restarts;     /* /proc/schedlat (debug kernel) */

struct clone_ctx {
    mm_struct_t *mm;
    uintptr_t *flags;
    uint64_t since;
    bool restart;
};

static bool clone_yield(void *arg, uintptr_t reached) {
    struct clone_ctx *c = arg;
    uint64_t now = clock_ns();

    if (now - c->since < CLONE_SLICE_NS) return true;
    c->mm->copy_cursor = reached;                           /* a write below it in the window restarts the copy (fault_page) */
    uint64_t seq = c->mm->seq;

    g_mm_clone_windows++;

    paging_flush_tlb_pd(c->mm->pgd_phys);
    spinlock_release_irqrestore(&c->mm->lock, *c->flags);   /* interrupts back on: a due clock event switches tasks here */
    if (need_resched()) schedule();
    *c->flags = spinlock_acquire_irqsave(&c->mm->lock);     /* taking it back is no change (mm_changed) */
    c->since = clock_ns();
    if (c->mm->seq == seq) return true;
    c->mm->copy_cursor = 0;                                 /* the next attempt has passed nothing yet */
    c->restart = true;
    g_mm_clone_restarts++;
    return false;
}

static mm_struct_t *dup_mm_serialised(mm_struct_t *parent) {
    uintptr_t flags = spinlock_acquire_irqsave(&parent->lock);
    uint64_t locked_at = clock_ns();

    if (!populate_shared(parent)) {
        spinlock_release_irqrestore(&parent->lock, flags);
        return NULL;
    }

    struct clone_ctx cc = { parent, &flags, locked_at, false };
    uintptr_t pgd;

    for (int attempt = 0;; attempt++) {
        uintptr_t abandoned = 0;

        cc.restart = false;
        pgd = paging_clone_directory(parent->pgd_phys, attempt < CLONE_RESTARTS ? clone_yield : NULL, &cc, &abandoned);
        if (pgd || !abandoned) break;
        spinlock_release_irqrestore(&parent->lock, flags);  /* the half-built copy is the child's alone: freed preemptibly */
        paging_free_user_space((void *)abandoned);
        put_frame(abandoned);
        flags = spinlock_acquire_irqsave(&parent->lock);    
        cc.since = clock_ns();
        if (!populate_shared(parent)) {                     /* the parent may have new shared mappings now */
            spinlock_release_irqrestore(&parent->lock, flags);
            return NULL;
        }
    }
    mm_struct_t *child = pgd ? create_mm((void *)pgd) : NULL;
    if (!child) {
        spinlock_release_irqrestore(&parent->lock, flags);
        if (pgd) {
            paging_free_user_space((void *)pgd);
            put_frame(pgd);
        }
        return NULL;
    }

    child->start_code = parent->start_code;   child->end_code = parent->end_code;
    child->start_data = parent->start_data;   child->end_data = parent->end_data;
    child->start_brk = parent->start_brk;     child->end_brk = parent->end_brk;
    child->start_stack = parent->start_stack;
    child->mmap_base = parent->mmap_base;

    for (struct rb_node *n = rb_tree_first(&parent->vma_tree); n; n = rb_node_next(n)) {
        vma_struct_t *pv = rb_entry(n, vma_struct_t, rb_node);
        vma_struct_t *cv = insert_locked(child, pv->vm_start, pv->vm_end, pv->vm_flags);
        if (cv) {
            cv->name = pv->name;
            cv->pgoff = pv->pgoff;
            cv->inode = pv->inode;
            vma_copied(cv);
        }
        if (!cv) {
            spinlock_release_irqrestore(&parent->lock, flags);
            destroy_mm(child);
            put_frame(pgd);
            return NULL;
        }
    }
    spinlock_release_irqrestore(&parent->lock, flags);
    return child;
}

/* Two threads that fork at once would abandon each other's copy at every window (each takes mm->lock): forks of one address
 * space take turns on a sleeping mutex instead, which does not count as a change of the parent. */
mm_struct_t *dup_mm(mm_struct_t *parent) {
    mutex_lock(&parent->fork_lock);
    uintptr_t flags = spinlock_acquire_irqsave(&parent->lock);

    parent->copier = get_current_task();                /* from here a write the copy has passed restarts it (fault_page) */
    parent->copy_cursor = 0;
    spinlock_release_irqrestore(&parent->lock, flags);
    mm_struct_t *child = dup_mm_serialised(parent);

    flags = spinlock_acquire_irqsave(&parent->lock);
    parent->copier = NULL;
    spinlock_release_irqrestore(&parent->lock, flags);
    mutex_unlock(&parent->fork_lock);
    return child;
}

/* --- Names (for /proc/self/maps) ---------------------------------------------------------------------------------- */

#define NAME_SLOTS 128
static char *g_names[NAME_SLOTS];
static spinlock_t g_names_lock;

const char *mm_intern_name(const char *path) {
    size_t len = strlen(path);
    char *copy = len < 256 ? kmalloc(len + 1) : NULL;
    const char *found = NULL;

    if (!copy)
        return NULL;
    memcpy(copy, path, len + 1);
    uintptr_t flags = spinlock_acquire_irqsave(&g_names_lock);
    for (int i = 0; i < NAME_SLOTS && !found; i++) {
        if (!g_names[i]) {
            g_names[i] = copy;
            copy = NULL;
            found = g_names[i];
        } else if (!strcmp(g_names[i], path)) {
            found = g_names[i];
        }
    }
    spinlock_release_irqrestore(&g_names_lock, flags);
    kfree(copy);
    return found;
}

const char *mm_find_name(const char *path) {
    const char *found = NULL;
    uintptr_t flags = spinlock_acquire_irqsave(&g_names_lock);

    for (int i = 0; i < NAME_SLOTS && g_names[i] && !found; i++)
        if (!strcmp(g_names[i], path))
            found = g_names[i];
    spinlock_release_irqrestore(&g_names_lock, flags);
    return found;
}

void mm_name_range(mm_struct_t *mm, uintptr_t start, uintptr_t end, const char *name, uint64_t pgoff) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    for (uintptr_t a = start; a < end;) {
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, a);
        if (!v)
            break;
        v->name = name;
        v->pgoff = pgoff + (a - start);
        a = v->vm_end;
    }
    spinlock_release_irqrestore(&mm->lock, flags);
}

static int pf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int pf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

size_t mm_render_maps(mm_struct_t *mm, char *out, size_t cap) {
    size_t len = 0;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n && len + 130 < cap; n = rb_node_next(n)) {
        vma_struct_t *v = rb_entry(n, vma_struct_t, rb_node);
        const char *name = v->name ? v->name : (v->vm_flags & VM_GROWS_DOWN) && v->vm_end == mm->start_stack ? "[stack]" :
                           (v->vm_flags & VM_HEAP) ? "[heap]" : "";
        len += (size_t)pf(out + len, cap - len, "%08lx-%08lx %c%c%c%c %08lx 00:00 0 %s%s\n", (unsigned long)v->vm_start,
                                (unsigned long)v->vm_end, (v->vm_flags & VM_READ) ? 'r' : '-', (v->vm_flags & VM_WRITE) ? 'w' : '-',
                                (v->vm_flags & VM_EXEC) ? 'x' : '-', (v->vm_flags & VM_SHARED) ? 's' : 'p', (unsigned long)v->pgoff,
                                name[0] ? "                   " : "", name);
    }
    spinlock_release_irqrestore(&mm->lock, flags);
    return len;
}

/* --- munmap / brk / mmap ------------------------------------------------------ */

/* Unlinks [start, end) from the VMA tree and drops its pages, with mm->lock held. A VMA strictly containing the range
 * splits in two; `*spare` supplies the second half (it is consumed when needed). The pages go in the same critical
 * section as the VMAs: once the range is free in the tree another thread may map it again, and must not find the old
 * pages (or have its new ones unmapped by us). */
static int remove_locked(mm_struct_t *mm, uintptr_t start, uintptr_t end, vma_struct_t **spare) {
    mm_changed(mm);                         /* dup_mm: the parent changed */
    vma_struct_t *v;

    while ((v = overlap(mm, start, end)) != NULL) {
        if (v->vm_start >= start && v->vm_end <= end) {
            vma_unlink(mm, v);
            vma_free(v);
        } else if (v->vm_start < start && v->vm_end > end) {
            **spare = *v;
            vma_copied(*spare);
            (*spare)->vm_start = end;
            (*spare)->pgoff += end - v->vm_start;
            v->vm_end = start;
            vma_link(mm, *spare);
            *spare = NULL;
        } else if (v->vm_start < start) {
            v->vm_end = start;
        } else {
            v->pgoff += end - v->vm_start;
            v->vm_start = end;
        }
    }
    return paging_unmap_range(mm->pgd_phys, start, end - start) ? -EINVAL : 0;
}

int remove_vma_range(mm_struct_t *mm, uintptr_t start, size_t length) {
    uintptr_t end = start + PAGE_ALIGN_UP(length);
    if (!mm || length == 0 || (start & PAGING_OFFSET_MASK) || end < start ||
        !user_range_ok(start, end))
        return -EINVAL;

    vma_struct_t *spare = vma_alloc();          /* reserved up front so that nothing can fail after the first change */
    if (!spare)
        return -ENOMEM;

    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    int rc = remove_locked(mm, start, end, &spare);
    spinlock_release_irqrestore(&mm->lock, flags);

    kfree(spare);
    return rc;
}

intptr_t mm_map_file_fixed(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t vm_flags, const struct vm_filemap *fm) {
    uintptr_t end = start + PAGE_ALIGN_UP(length);
    if (!mm || length == 0 || (start & PAGING_OFFSET_MASK) || end < start || !user_range_ok(start, end))
        return -EINVAL;

    vma_struct_t *spare = vma_alloc();
    if (!spare)
        return -ENOMEM;

    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    int rc = remove_locked(mm, start, end, &spare);
    if (!rc && !insert_locked_file(mm, start, end, vm_flags, fm))
        rc = -ENOMEM;
    spinlock_release_irqrestore(&mm->lock, flags);

    kfree(spare);
    return rc ? rc : (intptr_t)start;
}

intptr_t mm_map_fixed(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t vm_flags) {
    return mm_map_file_fixed(mm, start, length, vm_flags, NULL);
}

/* Splits v at addr (inside it): v keeps the lower part, `upper` becomes the higher one. */
static void vma_split(mm_struct_t *mm, vma_struct_t *v, uintptr_t addr, vma_struct_t *upper) {
    *upper = *v;
    vma_copied(upper);
    upper->vm_start = addr;
    upper->pgoff += addr - v->vm_start;
    v->vm_end = addr;
    vma_link(mm, upper);
}

/* A present PTE about to become writable in a private mapping: if other address spaces map the same frame (the vDSO, a
 * page-cache frame, a page shared since fork), it is made copy-on-write instead of writable, so the write fault copies it.
 * Only shared mappings (VM_SHARED) write through to a frame others see. */
static uint64_t guard_shared_frame(const vma_struct_t *v, uint64_t pte) {
    if (!(pte & PAGE_RW) || (v && (v->vm_flags & VM_SHARED)))
        return pte;
    if (get_frame_refcount(pte & PAGING_ADDR_MASK) <= 1)
        return pte;
    return (pte & ~(uint64_t)PAGE_RW) | PAGE_COW;
}

int mm_protect(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t prot_flags) {
    uintptr_t end = start + PAGE_ALIGN_UP(length);
    if (!mm || (start & PAGING_OFFSET_MASK) || end < start || !user_range_ok(start, end))
        return -EINVAL;
    if (length == 0)
        return 0;

    vma_struct_t *spare[2] = { vma_alloc(), vma_alloc() };      /* one per boundary that may split a VMA */
    int rc = spare[0] && spare[1] ? 0 : -ENOMEM;
    uint64_t prot = 0;

    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    for (uintptr_t a = start; !rc && a < end;) {                /* the range must be fully mapped */
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, a);
        if (!v)
            rc = -ENOMEM;
        else if ((prot_flags & VM_WRITE) && (v->vm_flags & VM_NOMAYWRITE))
            rc = -EACCES;                                       /* beyond the rights the mapping was made with */
        else
            a = v->vm_end;
    }
    if (!rc) {
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, start);
        if (v->vm_start < start)
            vma_split(mm, v, start, spare[0]), spare[0] = NULL;
        v = rbtree_find_vma(mm->vma_tree.root, end - 1);
        if (v->vm_end > end)
            vma_split(mm, v, end, spare[1]), spare[1] = NULL;

        for (uintptr_t a = start; a < end;) {
            v = rbtree_find_vma(mm->vma_tree.root, a);
            v->vm_flags = (v->vm_flags & ~(uint32_t)(VM_READ | VM_WRITE | VM_EXEC)) | prot_flags;
            v->page_prot = prot_of(v->vm_flags);
            prot = v->page_prot;
            a = v->vm_end;
        }
    }
    if (!rc) {
        /* Present pages get the new rights; copy-on-write pages stay read-only so that the write fault copies. Only a page that loses
         * rights (write, user, execute, present) can be used through a stale entry on another CPU: those pages get ONE flush for the
         * whole call, after the loop and before mm->lock is dropped and the call returns. A page that gains rights needs none: a
         * stale entry with fewer rights faults, a fault drops the entry (x86), and mm_fault finds the page table allows the access. */
        uintptr_t lo = end, hi = start;

        for (uintptr_t a = start; a < end; a += PAGE_SIZE) {
            pte_t *pte = paging_pte(mm->pgd_phys, a, false);
            if (!pte || !(*pte & PAGE_PRESENT))
                continue;
            uint64_t keep = *pte & (PAGING_ADDR_MASK | PAGE_ACCESSED | PAGE_DIRTY | PAGE_COW);
            bool cow = (*pte & PAGE_COW) != 0;
            vma_struct_t *pv = rbtree_find_vma(mm->vma_tree.root, a);

            /* A private page that still is the page cache's frame (read-only, no copy yet) must copy on write, never write through. */
            if (!cow && pv && pv->inode && !(pv->vm_flags & VM_SHARED) && !(*pte & PAGE_RW) && (prot & PAGE_RW)) {
                keep |= PAGE_COW;
                cow = true;
            }
            /* A shared file page that is not writable yet stays so: the write fault makes it writable and marks it dirty. */
            bool clean_shared = pv && pv->inode && (pv->vm_flags & VM_SHARED) && !(*pte & PAGE_RW);
            pte_t old = *pte, now = guard_shared_frame(pv, keep | (cow || clean_shared ? prot & ~PAGE_RW : prot));

            *pte = now;
            if (((old & ~now) & (PAGE_PRESENT | PAGE_RW | PAGE_USER)) || ((now & ~old) & PAGE_NX)) {
                if (a < lo) lo = a;
                hi = a + PAGE_SIZE;
            }
        }
        if (lo < hi) paging_flush_user_range_pd(mm->pgd_phys, lo, (hi - lo) / PAGE_SIZE);
    }
    mm_changed(mm);                         /* dup_mm: the parent may have changed */
    spinlock_release_irqrestore(&mm->lock, flags);
    kfree(spare[0]);
    kfree(spare[1]);
    if (rc)
        return rc;
    return 0;
}

uintptr_t mm_brk(mm_struct_t *mm, uintptr_t new_brk) {
    uintptr_t result;
    vma_struct_t *spare = vma_alloc();
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    if (new_brk == 0 || new_brk < mm->start_brk || new_brk - mm->start_brk > MM_BRK_MAX || !spare) {
        result = mm->end_brk;
        goto out;
    }
    uintptr_t heap = PAGE_ALIGN_UP(mm->start_brk);
    uintptr_t old_top = PAGE_ALIGN_UP(mm->end_brk);
    uintptr_t new_top = PAGE_ALIGN_UP(new_brk);
    if (new_top < heap)
        new_top = heap;

    result = mm->end_brk;
    if (new_top < old_top) {
        if (remove_locked(mm, new_top, old_top, &spare) == 0)
            result = mm->end_brk = new_brk;
    } else if (new_top > old_top) {
        bool ok = user_range_ok(heap, new_top) && !overlap(mm, old_top, new_top);
        if (ok) {
            vma_struct_t *v = (old_top > heap) ? rbtree_find_vma(mm->vma_tree.root, old_top - 1) : NULL;
            if (v)
                v->vm_end = new_top;
            else
                ok = insert_locked(mm, heap, new_top, VM_READ | VM_WRITE | VM_USER | VM_ANONYMOUS | VM_HEAP) != NULL;
        }
        if (ok)
            result = mm->end_brk = new_brk;
    } else {
        result = mm->end_brk = new_brk;
    }
out:
    mm_changed(mm);                         /* dup_mm: the parent may have changed */
    spinlock_release_irqrestore(&mm->lock, flags);
    kfree(spare);
    return result;
}

intptr_t mm_mmap_file(mm_struct_t *mm, uintptr_t hint, size_t len, uint32_t vm_flags, const struct vm_filemap *fm) {
    if (len == 0)
        return -EINVAL;
    len = PAGE_ALIGN_UP(len);
    if (len > MM_MMAP_LIMIT - MM_MMAP_BASE)
        return -ENOMEM;

    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    uintptr_t addr = 0;

    if (hint && !(hint & PAGING_OFFSET_MASK) && user_range_ok(hint, hint + len) &&
        hint + len > hint && !overlap(mm, hint, hint + len)) {
        addr = hint;
    } else {
        /* First fit between the existing VMAs of the mmap window. */
        uintptr_t cursor = mm->mmap_base;
        for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {
            vma_struct_t *v = rb_entry(n, vma_struct_t, rb_node);
            if (v->vm_end <= cursor)
                continue;
            if (v->vm_start >= cursor + len)
                break;
            cursor = v->vm_end;
        }
        if (cursor + len <= MM_MMAP_LIMIT)
            addr = cursor;
    }

    vma_struct_t *v = addr ? insert_locked_file(mm, addr, addr + len,
                                                vm_flags | VM_USER | (fm ? 0 : VM_ANONYMOUS), fm) : NULL;
    spinlock_release_irqrestore(&mm->lock, flags);
    return v ? (intptr_t)addr : -ENOMEM;
}

intptr_t mm_mmap_anon(mm_struct_t *mm, uintptr_t hint, size_t len, uint32_t vm_flags) {
    return mm_mmap_file(mm, hint, len, vm_flags, NULL);
}

void mm_describe(mm_struct_t *mm, uintptr_t addr, char *out, size_t cap) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, addr);

    if (!v)
        pf(out, cap, "no vma");
    else
        pf(out, cap, "vma %#lx-%#lx flags %#x off %#lx", (unsigned long)v->vm_start, (unsigned long)v->vm_end,
                 (unsigned)v->vm_flags, (unsigned long)v->pgoff);
    spinlock_release_irqrestore(&mm->lock, flags);
}

void mm_zap_file(mm_struct_t *mm, struct inode *ino, uint64_t first) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (struct rb_node *nd = rb_tree_first(&mm->vma_tree); nd; nd = rb_node_next(nd)) {
        vma_struct_t *v = rb_entry(nd, vma_struct_t, rb_node);

        if (v->inode != ino) continue;
        for (uintptr_t a = v->vm_start; a < v->vm_end; a += PAGE_SIZE) {
            uint64_t idx = (v->pgoff + (a - v->vm_start)) >> 12;
            pte_t *pte;

            if (idx < first || !(pte = paging_pte(mm->pgd_phys, a, false)) || !(*pte & PAGE_PRESENT)) continue;
            if ((*pte & PAGING_ADDR_MASK) != mc_page_phys(ino, idx)) continue;      /* a private copy stays */
            uintptr_t phys = *pte & PAGING_ADDR_MASK;

            *pte = 0;
            paging_invalidate_page_pd(mm->pgd_phys, (void *)a);
            put_frame(phys);
        }
    }
    mm_changed(mm);                         /* dup_mm: the parent may have changed */
    spinlock_release_irqrestore(&mm->lock, flags);
}

int mm_shared_file_inodes(mm_struct_t *mm, uintptr_t start, uintptr_t end, struct inode **out, int max) {
    int n = 0;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (struct rb_node *nd = rb_tree_first(&mm->vma_tree); nd && n < max; nd = rb_node_next(nd)) {
        vma_struct_t *v = rb_entry(nd, vma_struct_t, rb_node);
        bool seen = false;

        if (v->vm_end <= start || v->vm_start >= end || !v->inode || !(v->vm_flags & VM_SHARED) || !(v->vm_flags & VM_WRITE))
            continue;
        for (int i = 0; i < n; i++)
            seen |= out[i] == v->inode;
        if (!seen) {
            mc_map_get(v->inode);                   /* keeps it alive for the caller, who calls mc_map_put */
            out[n++] = v->inode;
        }
    }
    spinlock_release_irqrestore(&mm->lock, flags);
    return n;
}

/* --- Faults ------------------------------------------------------------------- */

#define STACK_GUARD_GAP (256ul * PAGE_SIZE)

/* Grow the stack VMA just above addr down to cover it. */
static vma_struct_t *grow_stack(mm_struct_t *mm, uintptr_t addr) {
    vma_struct_t *v = rbtree_find_first_above(mm->vma_tree.root, addr);
    uintptr_t low = PAGE_ALIGN_DOWN(addr);
    if (!v || !(v->vm_flags & VM_GROWS_DOWN) || low < USER_SPACE_MIN ||
        v->vm_end - low > MM_STACK_MAX)
        return NULL;
    uintptr_t gap = low > STACK_GUARD_GAP ? low - STACK_GUARD_GAP : 0;
    if (rbtree_find_overlap(mm->vma_tree.root, gap, low)) return NULL;     /* like Linux: keep a gap below a growing stack */
    v->vm_start = low;      /* no VMA lies between addr and v, so tree order is unchanged */
    mm_changed(mm);
    return v;
}

/* After a demand-zero fault, also map the next absent pages of the VMA (up to `end`) that share the
 * page table. Sequential first touches (heap growth, big buffers) then cost one fault instead of
 * FAULT_AROUND. Takes only spare memory and never triggers the OOM killer. */
static void fault_around(pte_t *pte, uint64_t prot, uintptr_t page, uintptr_t end) {
    for (unsigned i = 1; i < FAULT_AROUND; i++) {
        page += PAGE_SIZE;
        if (page >= end || !PTE_INDEX(page) || (pte[i] & PAGE_PRESENT))
            return;
        uintptr_t frame = frame_alloc_user_zeroed_spare();
        if (!frame)
            return;
        if (!(((uintptr_t)&pte[i]) & 63))
            paging_pte_mark(&pte[i]);           /* first entry of a new group of 8 (the faulting one's group is marked) */
        pte[i] = frame | prot;
    }
}

/* Make the page at `page` present (and writable if asked) with PTE flags prot.
 * `around` is the end of the VMA when neighbours may be mapped too, else 0.
 * Touches page tables only, never the VMA tree, so it runs without mm->lock. */
static int resolve(mm_struct_t *mm, const vma_struct_t *v, uintptr_t page, bool write, uintptr_t around) {
    uint64_t prot = v->page_prot;
    pte_t *pte = paging_pte(mm->pgd_phys, page, true);
    if (!pte)
        return VM_FAULT_OOM;

    if (!(*pte & PAGE_PRESENT)) {                       /* demand-zero page */
        uintptr_t frame = frame_alloc_user_zeroed();
        if (!frame)
            return VM_FAULT_OOM;
        *pte = frame | prot;
        if (around)
            fault_around(pte, prot, page, around);
        return VM_FAULT_OK;
    }
    if (!write || (*pte & PAGE_RW)) {
        if (write) asm volatile("invlpg (%0)" : : "r"(page) : "memory");      /* this CPU's entry is stale: another CPU made the page writable */
        return VM_FAULT_OK;
    }
    if (!(*pte & PAGE_COW)) {
        if (v->inode && (v->vm_flags & VM_SHARED) && (v->vm_flags & VM_WRITE)) {      /* first write to a shared file page */
            *pte |= PAGE_RW;
            mc_mark_dirty(v->inode, (v->pgoff + (page - v->vm_start)) >> 12);
            paging_invalidate_page_pd(mm->pgd_phys, (void *)page);
            return VM_FAULT_OK;
        }
        return VM_FAULT_SEGV;
    }

    uintptr_t shared = *pte & PAGING_ADDR_MASK;
    uint64_t flags = (*pte & PAGING_FLAG_MASK & ~PAGE_COW) | PAGE_RW;
    if (get_frame_refcount(shared) == 1) {              /* last owner: just reclaim it */
        *pte = shared | flags;
    } else {
        uintptr_t copy = frame_alloc_user();
        if (!copy)
            return VM_FAULT_OOM;
        frame_copy(copy, shared);
        *pte = copy | flags;
        put_frame(shared);
    }
    paging_invalidate_page_pd(mm->pgd_phys, (void *)page);
    return VM_FAULT_OK;
}

static bool vma_allows(const vma_struct_t *v, bool write, bool fetch) {
    if (fetch) return (v->vm_flags & VM_EXEC) && !(v->vm_flags & VM_FILEBACKED);   /* a fetch from a no-exec page would fault forever */
    return !(v->vm_flags & VM_FILEBACKED) &&
           (write ? (v->vm_flags & VM_WRITE) : (v->vm_flags & (VM_READ | VM_EXEC | VM_WRITE)));
}

/* Makes the page of addr usable. The VMA check and the page-table update happen under mm->lock: the kernel is preemptible
 * and a thread sharing the mm may fault the same page, so an unlocked demand-zero or COW fix could replace a page that
 * the other thread has already written to, or map memory that a concurrent munmap has just removed.
 * If memory is short the OOM killer frees some (outside the lock) and the fault is tried again from the lookup. */
#define FAULT_RETRY 1                   /* internal: the mapping changed while its page was being read; look again */

/* A page of a file mapping that is not present: take it from the page cache. Entered with mm->lock held (flags is what
 * it saved) and returns with it released. The page may have to be read from disk, which sleeps, so the lock is dropped
 * for that; the mapping is looked up again afterwards and the fault starts over if it changed meanwhile. */
#define FILE_AROUND 16                                 /* pages: the aligned window around a read fault that is mapped in one go */

/* The cached pages around `page` that are not mapped yet (mm->lock held, v is the VMA of `page`). */
static void file_around(mm_struct_t *mm, vma_struct_t *v, uintptr_t page) {
    uintptr_t win = page & ~(FILE_AROUND * PAGE_SIZE - 1);
    uintptr_t lo = win < v->vm_start ? v->vm_start : win, hi = win + FILE_AROUND * PAGE_SIZE;
    uint64_t prot = v->page_prot & ~(uint64_t)PAGE_RW;

    if (hi > v->vm_end) hi = v->vm_end;
    if (v->vm_flags & VM_WRITE && !(v->vm_flags & VM_SHARED)) prot |= PAGE_COW;
    for (uintptr_t a = lo; a < hi; a += PAGE_SIZE) {
        uintptr_t phys;
        pte_t *pte;

        if (a == page || !(pte = paging_pte(mm->pgd_phys, a, true)) || (*pte & PAGE_PRESENT)) continue;
        if (mc_peek_page(v->inode, (v->pgoff + (a - v->vm_start)) >> 12, &phys)) continue;
        *pte = phys | prot;
    }
}

static int resolve_filemap(mm_struct_t *mm, vma_struct_t *v, uintptr_t page, bool write, uintptr_t flags) {
    struct inode *ino = v->inode;
    uintptr_t start = v->vm_start, end = v->vm_end;
    uint64_t pgoff = v->pgoff, idx = (v->pgoff + (page - v->vm_start)) >> 12;
    uint32_t vflags = v->vm_flags;
    uintptr_t phys;
    int rc;

    mc_map_get(ino);                                    /* the mapping may go while the lock is off: keep the cache open */
    spinlock_release_irqrestore(&mm->lock, flags);
    rc = mc_get_page(ino, idx, &phys);
    flags = spinlock_acquire_irqsave(&mm->lock);
    mc_map_put(ino);
    if (rc) {
        spinlock_release_irqrestore(&mm->lock, flags);
        return rc == -ENOMEM ? VM_FAULT_OOM : VM_FAULT_BUS;
    }
    v = rbtree_find_vma(mm->vma_tree.root, page);
    pte_t *pte = v && v->inode == ino && v->vm_start == start && v->vm_end == end && v->pgoff == pgoff && v->vm_flags == vflags
                     ? paging_pte(mm->pgd_phys, page, true) : NULL;
    if (!pte || (*pte & PAGE_PRESENT)) {                /* gone, changed, or another thread was first */
        spinlock_release_irqrestore(&mm->lock, flags);
        put_frame(phys);
        return FAULT_RETRY;
    }
    uint64_t prot = v->page_prot;
    if (!(vflags & VM_SHARED)) {                        /* private: read-only (copy on write) until written */
        if (write) {
            uintptr_t copy = frame_alloc_user();

            if (!copy) {
                spinlock_release_irqrestore(&mm->lock, flags);
                put_frame(phys);
                return VM_FAULT_OOM;
            }
            frame_copy(copy, phys);
            *pte = copy | prot;
            put_frame(phys);
        } else {
            *pte = phys | ((vflags & VM_WRITE) ? ((prot & ~(uint64_t)PAGE_RW) | PAGE_COW) : prot);
        }
    } else if (write && (vflags & VM_WRITE)) {          /* shared: written, so dirty */
        *pte = phys | prot;
        mc_mark_dirty(ino, idx);
    } else {
        *pte = phys | (prot & ~(uint64_t)PAGE_RW);
    }
    if (!write) file_around(mm, v, page);
    spinlock_release_irqrestore(&mm->lock, flags);
    return VM_FAULT_OK;
}

/* The program's stack is mapped at its full size from the start; RLIMIT_STACK is how far down new pages may come. */
static bool below_stack_limit(const mm_struct_t *mm, const vma_struct_t *v, uintptr_t addr) {
    const pcb_t *p = get_current_process();

    return (v->vm_flags & VM_GROWS_DOWN) && v->vm_end == mm->start_stack && p && p->mm == mm && p->tg && v->vm_end - addr > p->tg->rlim[RL_STACK].cur;
}

static int fault_page(mm_struct_t *mm, uintptr_t addr, bool write, bool fetch, bool neighbours) {
    int r;

    for (int i = 0;; i++) {
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        if (write && mm->copier && mm->copier != get_current_task() && PAGE_ALIGN_DOWN(addr) < mm->copy_cursor)
            mm_changed(mm);                                     /* written where the copy has passed: that copy is not one moment any more */
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, addr);
        if (!v)
            v = grow_stack(mm, addr);
        if (!v || !vma_allows(v, write, fetch) || below_stack_limit(mm, v, addr)) {
            spinlock_release_irqrestore(&mm->lock, flags);
            return VM_FAULT_SEGV;
        }
        if (v->vm_flags & VM_FILEMAP) {
            pte_t *pte = v->inode ? paging_pte(mm->pgd_phys, PAGE_ALIGN_DOWN(addr), true) : NULL;

            if (!pte) {
                spinlock_release_irqrestore(&mm->lock, flags);
                return v->inode ? VM_FAULT_OOM : VM_FAULT_SEGV;
            }
            if (!(*pte & PAGE_PRESENT)) {
                r = resolve_filemap(mm, v, PAGE_ALIGN_DOWN(addr), write, flags);        /* releases the lock */
                if (r == FAULT_RETRY && i < 64)
                    continue;
                if (r == FAULT_RETRY)
                    r = VM_FAULT_OOM;
                if (r != VM_FAULT_OOM || i >= OOM_RETRIES || !oom_make_room())
                    return r;
                continue;
            }
        }
        r = resolve(mm, v, PAGE_ALIGN_DOWN(addr), write,
                    neighbours && !(v->vm_flags & (VM_GROWS_DOWN | VM_FILEMAP)) ? v->vm_end : 0);
        spinlock_release_irqrestore(&mm->lock, flags);
        if (r != VM_FAULT_OOM || i >= OOM_RETRIES || !oom_make_room())
            return r;
    }
}

int mm_fault(mm_struct_t *mm, uintptr_t addr, uint32_t error_code) {
    if (addr >= USER_SPACE_MAX)
        return VM_FAULT_SEGV;
    return fault_page(mm, addr, error_code & PAGE_FAULT_WRITE, error_code & PAGE_FAULT_INSTR, true);
}

bool mm_access_ok(mm_struct_t *mm, uintptr_t addr, size_t len, bool write, bool populate) {
    if (len == 0)
        return true;
    uintptr_t end = addr + len;
    if (end < addr || end > USER_SPACE_MAX)
        return false;

    for (uintptr_t a = addr; a < end;) {
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, a);
        bool ok = v && vma_allows(v, write, false);
        uintptr_t seg_end = ok ? (v->vm_end < end ? v->vm_end : end) : 0;
        spinlock_release_irqrestore(&mm->lock, flags);
        if (!ok)
            return false;

        if (populate) {
            for (uintptr_t p = PAGE_ALIGN_DOWN(a); p < seg_end; p += PAGE_SIZE) {
                pte_t *pte = paging_pte(mm->pgd_phys, p, false);
                /* A look without mm->lock, only to decide whether fault_page() has to be called; fault_page() decides under
                 * the lock. Another thread may change or unmap the page right after either way (the lock would not keep the
                 * answer true once it is dropped): callers that need the page to stay look again under the lock (user_byte,
                 * mm_poke), and a copy that finds it gone faults and is handled. */
                pte_t seen = pte ? RACE_BENIGN(*pte) : 0;

                if ((!(seen & PAGE_PRESENT) || (write && !(seen & PAGE_RW))) &&
                    fault_page(mm, p, write, false, false) != VM_FAULT_OK)
                    return false;
            }
        }
        a = seg_end;
    }
    return true;
}

/* Kernel address of the byte at addr once its page is present (and private to mm for a write), or NULL. The page is
 * populated outside the lock, so the PTE is read under it and the whole thing retried if another thread unmapped the
 * page in between. The address stays valid until the mapping is removed. */
static uint8_t *user_byte(mm_struct_t *mm, uintptr_t addr, size_t len, bool write) {
    for (int i = 0; i < 16; i++) {
        if (!mm_access_ok(mm, addr, len, write, true))
            return NULL;
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        pte_t *pte = paging_pte(mm->pgd_phys, addr, false);
        uint8_t *p = NULL;
        if (pte && (*pte & PAGE_PRESENT) && (!write || (*pte & PAGE_RW)))
            p = (uint8_t *)phys_to_virt(*pte & PAGING_ADDR_MASK) + (addr & PAGING_OFFSET_MASK);
        spinlock_release_irqrestore(&mm->lock, flags);
        if (p)
            return p;
    }
    return NULL;
}

int mm_poke(mm_struct_t *mm, uintptr_t addr, const void *src, size_t len) {
    const uint8_t *in = src;

    while (len) {
        size_t n = PAGE_SIZE - (addr & PAGING_OFFSET_MASK);

        if (n > len)
            n = len;
        /* The copy happens under the lock too: the page cannot be unmapped (and its frame freed) while it is written. */
        uintptr_t flags = 0;
        bool done = false;
        for (int i = 0; i < 16 && !done; i++) {
            if (!mm_access_ok(mm, addr, n, true, true))
                return -EFAULT;
            flags = spinlock_acquire_irqsave(&mm->lock);
            pte_t *pte = paging_pte(mm->pgd_phys, addr, false);
            if (pte && (*pte & PAGE_PRESENT) && (*pte & PAGE_RW)) {
                memcpy((uint8_t *)phys_to_virt(*pte & PAGING_ADDR_MASK) + (addr & PAGING_OFFSET_MASK), in, n);
                done = true;
            }
            spinlock_release_irqrestore(&mm->lock, flags);
        }
        if (!done)
            return -EFAULT;
        addr += n;
        in += n;
        len -= n;
    }
    return 0;
}

uint32_t *mm_user_word(mm_struct_t *mm, uintptr_t addr, bool write) {
    if (addr & 3)
        return NULL;
    return (uint32_t *)user_byte(mm, addr, 4, write);
}

uintptr_t mm_shared_phys(mm_struct_t *mm, uintptr_t addr) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, addr);
    bool shared = v && (v->vm_flags & VM_SHARED);
    spinlock_release_irqrestore(&mm->lock, flags);
    if (!shared || !mm_access_ok(mm, addr, 1, false, true))
        return 0;
    pte_t *pte = paging_pte(mm->pgd_phys, addr, false);
    return pte && (*pte & PAGE_PRESENT) ? (*pte & PAGING_ADDR_MASK) | (addr & PAGING_OFFSET_MASK) : 0;
}

int mm_page_state(mm_struct_t *mm, uintptr_t addr) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, addr);
    pte_t *pte = v ? paging_pte(mm->pgd_phys, addr, false) : NULL;
    int r = !v ? -1 : (pte && (*pte & PAGE_PRESENT)) ? 1 : 0;

    spinlock_release_irqrestore(&mm->lock, flags);
    return r;
}

bool mm_range_mapped(mm_struct_t *mm, uintptr_t start, uintptr_t end) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    bool r = overlap(mm, start, end) != NULL;
    spinlock_release_irqrestore(&mm->lock, flags);
    return r;
}

bool mm_shm_next(mm_struct_t *mm, uintptr_t addr, const struct inode **ino, uintptr_t *start, size_t *len) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    bool found = false;

    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n && !found; n = rb_node_next(n)) {
        const vma_struct_t *v = rb_entry(n, vma_struct_t, rb_node);
        if (!(v->vm_flags & VM_SYSVSHM) || v->vm_start < addr || v->vm_start - addr != v->pgoff || (*ino && v->inode != *ino)) continue;
        found = true;
        *ino = v->inode;
        *start = v->vm_start;
        *len = v->vm_end - v->vm_start;
    }
    spinlock_release_irqrestore(&mm->lock, flags);
    return found;
}

uint32_t mm_vma_flags(mm_struct_t *mm, uintptr_t addr) {
    uintptr_t f = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, addr);
    uint32_t flags = v ? v->vm_flags : 0;

    spinlock_release_irqrestore(&mm->lock, f);
    return flags;
}

int mm_zap(mm_struct_t *mm, uintptr_t start, size_t length, bool drop) {
    uintptr_t end = start + length;
    int rc = 0;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (uintptr_t a = start; !rc && a < end;) {            /* mapped everywhere and nowhere shared, checked with the pages gone */
        vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, a);
        if (!v)
            rc = -ENOMEM;
        else if (v->vm_flags & VM_SHARED)
            rc = -EINVAL;
        else
            a = v->vm_end;
    }
    if (!rc && drop)
        rc = paging_unmap_range(mm->pgd_phys, start, length) ? -EINVAL : 0;     /* the next touch faults in a zero page */
    mm_changed(mm);                         /* dup_mm: the parent may have changed */
    spinlock_release_irqrestore(&mm->lock, flags);
    return rc;
}

intptr_t mm_remap(mm_struct_t *mm, uintptr_t old, size_t oldlen, size_t newlen, bool may_move) {
    uintptr_t old_end = old + oldlen, at = 0;
    intptr_t rc = 0;
    vma_struct_t *spare = vma_alloc();
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
    vma_struct_t *v = rbtree_find_vma(mm->vma_tree.root, old);

    if (!spare)
        rc = -ENOMEM;
    for (uintptr_t a = old; !rc && a < old_end;) {          /* one private VMA, as Linux requires for moving */
        vma_struct_t *w = rbtree_find_vma(mm->vma_tree.root, a);
        if (!w)
            rc = -EFAULT;
        else if (w->vm_flags & (VM_SHARED | VM_FILEMAP | VM_NOMAYWRITE))
            rc = -EINVAL;
        else
            a = w->vm_end;
    }
    if (!rc && newlen <= oldlen) {
        rc = newlen == oldlen ? (intptr_t)old : remove_locked(mm, old + newlen, old_end, &spare);
        if (!rc)
            rc = (intptr_t)old;
    } else if (!rc) {
        uint32_t keep = v->vm_flags;
        bool grow_in_place = v->vm_end == old_end && !overlap(mm, old_end, old + newlen) &&
                             user_range_ok(old, old + newlen);
        if (grow_in_place) {
            v->vm_end = old + newlen;                           /* the VMA ends exactly at the old end: extend it */
            rc = (intptr_t)old;
        } else if (!may_move) {
            rc = -ENOMEM;
        } else {
            uintptr_t cursor = mm->mmap_base;                    /* first fit for the new range */
            for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {
                vma_struct_t *w = rb_entry(n, vma_struct_t, rb_node);
                if (w->vm_end <= cursor)
                    continue;
                if (w->vm_start >= cursor + newlen)
                    break;
                cursor = w->vm_end;
            }
            at = cursor;
            if (at + newlen > MM_MMAP_LIMIT || !insert_locked(mm, at, at + newlen, keep)) {
                rc = -ENOMEM;
            } else {
                for (uintptr_t off = 0; off < oldlen; off += PAGE_SIZE) {      /* the pages move: no copy, no window */
                    pte_t *from = paging_pte(mm->pgd_phys, old + off, false);
                    if (!from || !(*from & PAGE_PRESENT))
                        continue;
                    pte_t *to = paging_pte(mm->pgd_phys, at + off, true);
                    if (!to) {
                        rc = -ENOMEM;
                        break;
                    }
                    *to = *from;
                    *from = 0;
                    paging_invalidate_page_pd(mm->pgd_phys, (void *)(old + off));
                }
                if (!rc) {
                    remove_locked(mm, old, old_end, &spare);   /* only empty page tables are left behind */
                    rc = (intptr_t)at;
                }
            }
        }
    }
    mm_changed(mm);                         /* dup_mm: the parent may have changed */
    spinlock_release_irqrestore(&mm->lock, flags);
    kfree(spare);
    return rc;
}
