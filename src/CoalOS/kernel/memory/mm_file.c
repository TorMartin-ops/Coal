/**
 * @file mm_file.c
 * @brief Shared file mappings: write-back of the pages a process wrote.
 *
 * A MAP_SHARED mapping of a file is filled with a copy of the file at mmap time and its pages are shared with fork
 * children, so every process that inherited it sees the same memory. What the processes write reaches the file when they
 * ask (msync), when the range is unmapped and when the address space goes away: the dirty pages of the VMA are written at
 * their file offset, never past the end of the file. Other openers of the file do not see the changes before that.
 */
#define LOG_MODULE "mmfile"

#include <kernel/memory/mm.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/frame.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/rbtree.h>
#include <kernel/lib/string.h>
#include <kernel/process/scheduler.h>

static bool shared_file(const vma_struct_t *v) {
    return (v->vm_flags & VM_SHFILE) && v->name && (v->vm_flags & VM_WRITE);
}

void mm_clean_range(mm_struct_t *mm, uintptr_t start, uintptr_t end) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (uintptr_t a = start; a < end; a += PAGE_SIZE) {
        pte_t *pte = paging_pte(mm->pgd_phys, a, false);
        if (pte && (*pte & PAGE_PRESENT) && (*pte & PAGE_DIRTY)) {
            *pte &= ~PAGE_DIRTY;
            paging_invalidate_page((void *)a);
        }
    }
    spinlock_release_irqrestore(&mm->lock, flags);
}

bool mm_has_shared_file(mm_struct_t *mm) {
    bool any = false;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n && !any; n = rb_node_next(n))
        any = shared_file(rb_entry(n, vma_struct_t, rb_node));
    spinlock_release_irqrestore(&mm->lock, flags);
    return any;
}

/* Writes the dirty pages of [start, end) of shared file mappings. One page is copied out under the lock, written outside. */
static struct tcb *g_sync_owner;           /* the task writing back: its own file I/O must not trigger the coherence hooks */

static int file_sync(mm_struct_t *mm, uintptr_t start, uintptr_t end, const char *only) {
    uint8_t *page = kmalloc(PAGE_SIZE);
    int rc = 0;
    uintptr_t a = PAGE_ALIGN_DOWN(start);

    if (!page)
        return -ENOMEM;
    while (a < end && !rc) {
        char name[256];
        uint64_t off = 0;
        bool dirty = false, more = true;
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        vma_struct_t *v = NULL;

        for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {      /* first VMA ending above a */
            vma_struct_t *c = rb_entry(n, vma_struct_t, rb_node);
            if (c->vm_end > a) { v = c; break; }
        }
        while (v && v->vm_start < end && (!shared_file(v) || (only && v->name != only))) {    /* skip the others in this pass, not one tree walk each */
            struct rb_node *nx = rb_node_next(&v->rb_node);
            v = nx ? rb_entry(nx, vma_struct_t, rb_node) : NULL;
        }
        if (!v || v->vm_start >= end) {
            more = false;
        } else {
            if (a < v->vm_start)
                a = v->vm_start;
            pte_t *pte = paging_pte(mm->pgd_phys, a, false);
            if (pte && (*pte & PAGE_PRESENT) && (*pte & PAGE_DIRTY)) {
                memcpy(page, phys_to_virt(*pte & PAGING_ADDR_MASK), PAGE_SIZE);
                *pte &= ~PAGE_DIRTY;
                paging_invalidate_page((void *)a);
                strncpy(name, v->name, sizeof name - 1);
                name[sizeof name - 1] = 0;
                off = v->pgoff + (a - v->vm_start);
                dirty = true;
            }
            a += PAGE_SIZE;
        }
        spinlock_release_irqrestore(&mm->lock, flags);
        if (!more)
            break;
        if (!dirty)
            continue;

        file_t *f;
        g_sync_owner = get_current_task();
        if (vfs_open(name, O_RDWR, 0, &f) != 0) {
            g_sync_owner = NULL;
            continue;                           /* the file is gone or no longer writable: nothing to write to */
        }
        struct kstat st;
        size_t n = PAGE_SIZE;
        if (vfs_getattr(&f->path, &st) == 0) {
            if (off >= (uint64_t)st.st_size) n = 0;
            else if (st.st_size - off < n) n = (size_t)(st.st_size - off);       /* never grows the file */
        }
        if (n && vfs_pwrite(f, page, n, (off_t)off) < 0)
            rc = -EIO;
        vfs_close(f);
        g_sync_owner = NULL;
    }
    kfree(page);
    return rc;
}

int mm_file_sync(mm_struct_t *mm, uintptr_t start, uintptr_t end) { return file_sync(mm, start, end, NULL); }

/* ---- Coherence with read and write ----------------------------------------------------------------------------------- */

static mm_struct_t *g_shf_head;
static spinlock_t g_shf_lock;
static volatile int g_shf_count;

void mm_file_register(mm_struct_t *mm) {
    uintptr_t flags = spinlock_acquire_irqsave(&g_shf_lock);

    if (!mm->shf_listed) {
        mm->shf_listed = true;
        mm->shf_next = g_shf_head;
        g_shf_head = mm;
        g_shf_count++;
    }
    spinlock_release_irqrestore(&g_shf_lock, flags);
}

void mm_file_unregister(mm_struct_t *mm) {
    uintptr_t flags = spinlock_acquire_irqsave(&g_shf_lock);

    if (mm->shf_listed) {
        for (mm_struct_t **pp = &g_shf_head; *pp; pp = &(*pp)->shf_next) {
            if (*pp == mm) {
                *pp = mm->shf_next;
                break;
            }
        }
        mm->shf_listed = false;
        g_shf_count--;
    }
    spinlock_release_irqrestore(&g_shf_lock, flags);
}

#define MAX_LISTED 16

/* A reference unless the last user has already left (the address space is then being freed). */
static bool mm_tryget(mm_struct_t *mm) {
    int u = __atomic_load_n(&mm->users, __ATOMIC_ACQUIRE);

    while (u > 0)
        if (__atomic_compare_exchange_n(&mm->users, &u, u + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return true;
    return false;
}

/* The address spaces with shared file mappings, each with a reference. */
static int listed_mms(mm_struct_t **out) {
    int n = 0;
    uintptr_t flags = spinlock_acquire_irqsave(&g_shf_lock);

    for (mm_struct_t *m = g_shf_head; m && n < MAX_LISTED; m = m->shf_next) {
        if (mm_tryget(m)) out[n++] = m;                 /* one whose last user has left is being torn down: not ours to revive */
    }
    spinlock_release_irqrestore(&g_shf_lock, flags);
    return n;
}

/* The interned name of the file, or NULL if no VMA can carry it (then nothing maps the file). */
static const char *name_of(file_t *f) {
    char path[256];

    if (!f->path.dentry || d_path(&f->path, path, sizeof path) <= 0)
        return NULL;
    return mm_find_name(path);
}

void mm_file_before_read(file_t *f) {
    mm_struct_t *mms[MAX_LISTED];
    const char *name;

    if (!g_shf_count || g_sync_owner == get_current_task() || !(name = name_of(f)))
        return;
    int n = listed_mms(mms);
    for (int i = 0; i < n; i++) {
        file_sync(mms[i], USER_SPACE_MIN, USER_SPACE_MAX, name);
        mm_put(mms[i]);
    }
}

/* New file contents into the clean mapped pages of `name` that overlap [pos, pos + len). */
static void refresh(mm_struct_t *mm, const char *name, uint64_t pos, uint64_t len, file_t *rd, uint8_t *tmp) {
    uintptr_t a = USER_SPACE_MIN;

    for (;;) {
        uintptr_t phys = 0;
        uint64_t off = 0;
        bool more = true;
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        vma_struct_t *v = NULL;

        for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {
            vma_struct_t *c = rb_entry(n, vma_struct_t, rb_node);
            if (c->vm_end > a) { v = c; break; }
        }
        if (!v) {
            more = false;
        } else if (v->name != name || !(v->vm_flags & VM_SHFILE)) {
            a = v->vm_end;
        } else {
            if (a < v->vm_start)
                a = v->vm_start;
            off = v->pgoff + (a - v->vm_start);
            if (off + PAGE_SIZE > pos && off < pos + len) {
                pte_t *pte = paging_pte(mm->pgd_phys, a, false);
                if (pte && (*pte & PAGE_PRESENT) && !(*pte & PAGE_DIRTY)) {
                    phys = *pte & PAGING_ADDR_MASK;
                    get_frame(phys);
                }
            }
            a += PAGE_SIZE;
        }
        spinlock_release_irqrestore(&mm->lock, flags);
        if (!more)
            return;
        if (!phys)
            continue;
        ssize_t got = vfs_pread(rd, tmp, PAGE_SIZE, (off_t)off);
        if (got < 0)
            got = 0;
        memset(tmp + got, 0, PAGE_SIZE - (size_t)got);
        memcpy(phys_to_virt(phys), tmp, PAGE_SIZE);
        put_frame(phys);
    }
}

void mm_file_after_write(file_t *f, uint64_t pos, int64_t len) {
    mm_struct_t *mms[MAX_LISTED];
    const char *name;
    char path[256];

    if (len <= 0 || !g_shf_count || g_sync_owner == get_current_task() || !(name = name_of(f)))
        return;
    if (d_path(&f->path, path, sizeof path) <= 0)
        return;
    uint8_t *tmp = kmalloc(PAGE_SIZE);
    file_t *rd;
    if (!tmp)
        return;
    g_sync_owner = get_current_task();
    if (vfs_open(path, O_RDONLY, 0, &rd) == 0) {
        int n = listed_mms(mms);
        for (int i = 0; i < n; i++) {
            refresh(mms[i], name, pos, (uint64_t)len, rd, tmp);
            mm_put(mms[i]);
        }
        vfs_close(rd);
    }
    g_sync_owner = NULL;
    kfree(tmp);
}
