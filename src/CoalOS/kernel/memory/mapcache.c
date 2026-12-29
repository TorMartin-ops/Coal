/**
 * @file mapcache.c
 * @brief Page cache of regular files (see mapcache.h).
 *
 * Locking: pc->lock (irq-safe spinlock) guards the page tree and the dirty counts; it is never held across file I/O.
 * pc->klock (sleeping) lets one task at a time open the files the cache reads and writes with. g_pc_lock guards the list
 * of all caches; its order is g_pc_lock, then pc->lock. Nothing here takes an address-space lock, and the address-space
 * code only calls the non-sleeping entry points (mc_map_get, mc_map_put, mc_mark_dirty) under its own lock.
 *
 * Life of a cache: it goes with its inode, and its open files hold the inode. They are taken out of an idle cache (nmaps 0)
 * under g_pc_lock and pc->lock, in the same section that finds it idle. So a cache that is counted in nmaps stays, and whoever
 * gives up the count or takes the files does not look at it again after g_pc_lock.
 */
#define LOG_MODULE "mapcache"

#include <kernel/memory/mapcache.h>
#include <kernel/memory/mm.h>
#include <kernel/process/process.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/paging.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/rbtree.h>
#include <kernel/lib/string.h>
#include <kernel/sync/spinlock.h>
#include <kernel/sync/mutex.h>
#include <kernel/core/log.h>

struct cpage {
    struct rb_node rb;
    uint64_t idx;
    uintptr_t phys;                     /* the cache owns one reference */
    bool dirty;
};

struct pcache {
    struct inode *ino;
    spinlock_t lock;
    struct rb_tree pages;
    uint32_t nmaps;                     /* VMAs (and fills in progress) that use the cache; atomic */
    uint32_t ndirty;                    /* pages with `dirty` set; written under lock, read without */
    size_t npages;
    mutex_t klock;                      /* held while rf and wf are opened */
    mutex_t flush_lock;                 /* one flush at a time */
    file_t *rf, *wf;
    struct vma_struct *vmas;            /* every VMA mapping the file, linked through rm_next */
    uint32_t nvmas;
    uint32_t flush_gen;                 /* the last mc_flush_all pass that took it */
    struct pcache *next;                /* g_pcs */
};

static struct pcache *g_pcs;
static spinlock_t g_pc_lock;
static size_t g_total_pages;

static struct cpage *cp_find(struct pcache *pc, uint64_t idx) {
    struct rb_node *n = pc->pages.root;

    while (n) {
        struct cpage *c = rb_entry(n, struct cpage, rb);

        if (idx == c->idx) return c;
        n = idx < c->idx ? n->left : n->right;
    }
    return NULL;
}

/* The page with the lowest index >= idx. */
static struct cpage *cp_find_ge(struct pcache *pc, uint64_t idx) {
    struct rb_node *n = pc->pages.root;
    struct cpage *best = NULL;

    while (n) {
        struct cpage *c = rb_entry(n, struct cpage, rb);

        if (c->idx >= idx) {
            best = c;
            n = n->left;
        } else {
            n = n->right;
        }
    }
    return best;
}

static struct cpage *cp_next(struct cpage *cp) {
    struct rb_node *n = rb_node_next(&cp->rb);

    return n ? rb_entry(n, struct cpage, rb) : NULL;
}

static void cp_insert(struct pcache *pc, struct cpage *cp) {
    struct rb_node **link = &pc->pages.root, *parent = NULL;
    bool left = true;

    while (*link) {
        struct cpage *c = rb_entry(*link, struct cpage, rb);

        parent = *link;
        left = cp->idx < c->idx;
        link = left ? &parent->left : &parent->right;
    }
    rb_tree_insert_at(&pc->pages, parent, &cp->rb, left);
    pc->npages++;
    __atomic_add_fetch(&g_total_pages, 1, __ATOMIC_RELAXED);
}

/* Takes the page out of the tree (pc->lock held); the caller puts the frame and frees the node. */
static void cp_unlink(struct pcache *pc, struct cpage *cp) {
    rb_tree_remove(&pc->pages, &cp->rb);
    pc->npages--;
    __atomic_sub_fetch(&g_total_pages, 1, __ATOMIC_RELAXED);
    if (cp->dirty) pc->ndirty--;
}

static struct pcache *pc_of(struct inode *ino, bool create) {
    struct pcache *pc = __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE), *fresh;

    if (pc || !create) return pc;
    fresh = kmalloc(sizeof(*fresh));
    if (!fresh) return NULL;
    memset(fresh, 0, sizeof(*fresh));
    fresh->ino = ino;
    spinlock_init(&fresh->lock);
    rb_tree_init(&fresh->pages);
    pc = NULL;
    if (!__atomic_compare_exchange_n(&ino->pc, &pc, fresh, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        kfree(fresh);
        return pc;
    }
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
    fresh->next = g_pcs;
    g_pcs = fresh;
    spinlock_release_irqrestore(&g_pc_lock, fl);
    return fresh;
}

static uint64_t file_size(file_t *f) {
    struct kstat st;

    return vfs_fstat(f, &st) == 0 && st.st_size > 0 ? (uint64_t)st.st_size : 0;
}

/* ---- opening ------------------------------------------------------------------------------------------------------ */

/* Set when the last user of the cache of an unlinked file went: mc_close_unlinked() closes such caches at the next point
 * that may sleep, so that the file's space is free when munmap, exit or execve returns instead of at the flusher's tick. */
static uint32_t g_unlinked_idle;

static void flush_pc(struct pcache *pc);

/* Drops one use of the cache (a VMA, or a pin by a fill or a flush); never sleeps. The cache may be gone afterwards. */
static void maps_put(struct pcache *pc) {
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);

    if (__atomic_sub_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL) == 0 && pc->ino->nlink == 0)
        __atomic_store_n(&g_unlinked_idle, 1, __ATOMIC_RELEASE);
    spinlock_release_irqrestore(&g_pc_lock, fl);
}

/* Opens a file for the cache. pc->klock is held and the cache counted; those that look for idle caches see the file whole or not at all. */
static int open_file(struct pcache *pc, const struct path *path, int flags, file_t **slot) {
    file_t *f;
    int rc = vfs_open_path(path, flags, &f);

    if (rc) return rc;
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
    spinlock_acquire(&pc->lock);
    *slot = f;
    spinlock_release(&pc->lock);
    spinlock_release_irqrestore(&g_pc_lock, fl);
    return 0;
}

int mc_attach(struct inode *ino, const struct path *path, bool writable) {
    struct pcache *pc = pc_of(ino, true);
    int rc = 0;

    if (!pc) return -ENOMEM;
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);        /* counted first: from here on nobody closes the files */
    __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);
    spinlock_release_irqrestore(&g_pc_lock, fl);
    mutex_lock(&pc->klock);
    if (!pc->rf) rc = open_file(pc, path, O_RDONLY, &pc->rf);
    if (rc == 0 && writable && !pc->wf) rc = open_file(pc, path, O_RDWR, &pc->wf);
    mutex_unlock(&pc->klock);
    if (rc) maps_put(pc);
    return rc;
}

void mc_map_get(struct inode *ino) { __atomic_add_fetch(&ino->pc->nmaps, 1, __ATOMIC_ACQ_REL); }
void mc_map_put(struct inode *ino) { maps_put(ino->pc); }

/* Takes the files out of an idle cache (nothing maps it, nothing is dirty); g_pc_lock is held. The caller closes them without
 * looking at the cache again: the last reference of the inode may be theirs, and another task may have freed it meanwhile. */
static bool take_files(struct pcache *pc, file_t *f[2]) {
    bool idle;

    if (!pc->rf && !pc->wf) return false;
    spinlock_acquire(&pc->lock);
    idle = !__atomic_load_n(&pc->nmaps, __ATOMIC_ACQUIRE) && !pc->ndirty;
    if (idle) {
        f[0] = pc->rf;
        f[1] = pc->wf;
        pc->rf = pc->wf = NULL;
    }
    spinlock_release(&pc->lock);
    return idle;
}

static void close_files(file_t *f[2]) {
    for (int i = 0; i < 2; i++) if (f[i]) vfs_close(f[i]);
}

void mc_close_idle(void) {
    for (;;) {
        file_t *f[2];
        struct pcache *pc;

        uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
        for (pc = g_pcs; pc && !take_files(pc, f); pc = pc->next) { }
        spinlock_release_irqrestore(&g_pc_lock, fl);
        if (!pc) return;
        close_files(f);
    }
}

void mc_close_inode(struct inode *ino) {
    struct pcache *pc = ino ? __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE) : NULL;
    file_t *f[2];

    if (!pc) return;
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
    bool idle = take_files(pc, f);
    spinlock_release_irqrestore(&g_pc_lock, fl);
    if (idle) close_files(f);
}

void mc_close_unlinked(void) {
    if (!__atomic_exchange_n(&g_unlinked_idle, 0, __ATOMIC_ACQ_REL)) return;
    for (;;) {
        file_t *f[2];
        struct pcache *pc;

        uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
        for (pc = g_pcs; pc; pc = pc->next)
            if ((pc->rf || pc->wf) && pc->ino->nlink == 0 && !__atomic_load_n(&pc->nmaps, __ATOMIC_ACQUIRE)) break;
        if (pc && pc->ndirty) {                     /* pages written through a shared mapping: pinned while they are flushed */
            __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);
            spinlock_release_irqrestore(&g_pc_lock, fl);
            flush_pc(pc);
            fl = spinlock_acquire_irqsave(&g_pc_lock);
            __atomic_sub_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);
        }
        bool idle = pc && take_files(pc, f);
        spinlock_release_irqrestore(&g_pc_lock, fl);
        if (!idle) return;                          /* none, mapped again, or a page could not be written: the flusher retries */
        close_files(f);
    }
}

/* ---- pages -------------------------------------------------------------------------------------------------------- */

/* Reads page idx of the file into the frame; the rest of the page stays as it is (zero for a fresh frame). */
static void fill_frame(file_t *f, uint64_t idx, uintptr_t phys, uint64_t size) {
    uint64_t off = idx << 12;
    size_t len = off >= size ? 0 : (size - off < PAGE_SIZE ? (size_t)(size - off) : PAGE_SIZE);

    if (len) f->vnode->fs_driver->read(f->vnode, (off_t)off, phys_to_virt(phys), len);
}

/* Adds the page after a fill: reads page idx into a fresh frame and inserts it. *phys gets a reference for the caller when
 * it is not NULL. 0, -ENOMEM, or -EEXIST when somebody else was first (then *phys is that page, with a reference). */
static int fill_page(struct pcache *pc, file_t *rf, uint64_t idx, uint64_t size, uintptr_t *phys) {
    struct cpage *fresh = kmalloc(sizeof(*fresh));
    uintptr_t frame = frame_alloc_user_zeroed();
    int rc = 0;

    if (!fresh || !frame) {
        kfree(fresh);
        if (frame) put_frame(frame);
        return -ENOMEM;
    }
    fill_frame(rf, idx, frame, size);
    fresh->idx = idx;
    fresh->phys = frame;
    fresh->dirty = false;
    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    struct cpage *cp = cp_find(pc, idx);
    if (cp) {                                                   /* somebody else was first */
        if (phys) { get_frame(cp->phys); *phys = cp->phys; }
        rc = -EEXIST;
    } else {
        cp_insert(pc, fresh);
        if (phys) { get_frame(frame); *phys = frame; }
        fresh = NULL;                                           /* the cache's reference is the allocation's */
        frame = 0;
    }
    spinlock_release_irqrestore(&pc->lock, fl);
    if (frame) put_frame(frame);
    kfree(fresh);
    return rc;
}

#define READAHEAD 8                                             /* pages read around a missing one (aligned window) */

int mc_get_page(struct inode *ino, uint64_t idx, uintptr_t *phys) {
    struct pcache *pc = ino->pc;
    struct cpage *cp;
    uint64_t size;
    int rc = 0;

    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    cp = cp_find(pc, idx);
    if (cp) {
        get_frame(cp->phys);
        *phys = cp->phys;
        spinlock_release_irqrestore(&pc->lock, fl);
        return 0;
    }
    spinlock_release_irqrestore(&pc->lock, fl);

    __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);        /* keeps the file open while this fill runs */
    file_t *rf = pc->rf;
    if (!rf) { rc = -EIO; goto out; }
    size = file_size(rf);
    if ((idx << 12) >= size) { rc = -EFAULT; goto out; }
    rc = fill_page(pc, rf, idx, size, phys);
    if (rc == -EEXIST) rc = 0;
    if (rc) goto out;
    for (uint64_t j = idx + 1; j < (idx | (READAHEAD - 1)) + 1 && (j << 12) < size; j++) {    /* the rest of the window, if absent */
        fl = spinlock_acquire_irqsave(&pc->lock);
        bool have = cp_find(pc, j) != NULL;
        spinlock_release_irqrestore(&pc->lock, fl);
        if (!have && fill_page(pc, rf, j, size, NULL) == -ENOMEM) break;
    }
out:
    maps_put(pc);
    return rc;
}

void mc_mark_dirty(struct inode *ino, uint64_t idx) {
    struct pcache *pc = ino->pc;

    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    struct cpage *cp = cp_find(pc, idx);
    if (cp && !cp->dirty) {
        cp->dirty = true;
        pc->ndirty++;
    }
    spinlock_release_irqrestore(&pc->lock, fl);
}

/* ---- writing back ------------------------------------------------------------------------------------------------- */

/* `pc` is pinned by the caller (nmaps raised). */
static void flush_pc(struct pcache *pc) {
    uint64_t cursor = 0, size;
    file_t *wf;

    mutex_lock(&pc->flush_lock);
    wf = pc->wf;                                                /* open while pages are dirty */
    if (!wf || !pc->ndirty) { mutex_unlock(&pc->flush_lock); return; }
    size = file_size(wf);
    for (;;) {
        struct { uint64_t idx; uintptr_t phys; } b[8];
        int n = 0;

        uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
        for (struct cpage *cp = cp_find_ge(pc, cursor); cp && n < 8; cp = cp_next(cp)) {
            if (!cp->dirty) continue;
            get_frame(cp->phys);
            b[n].idx = cp->idx;
            b[n++].phys = cp->phys;
        }
        spinlock_release_irqrestore(&pc->lock, fl);
        if (!n) break;
        cursor = b[n - 1].idx + 1;
        for (int i = 0; i < n; i++) {
            uint64_t off = b[i].idx << 12;
            size_t len = off >= size ? 0 : (size - off < PAGE_SIZE ? (size_t)(size - off) : PAGE_SIZE);

            if (len) wf->vnode->fs_driver->write(wf->vnode, (off_t)off, phys_to_virt(b[i].phys), len);   /* never grows the file */
            put_frame(b[i].phys);
        }
        fl = spinlock_acquire_irqsave(&pc->lock);
        for (int i = 0; i < n; i++) {
            struct cpage *cp = cp_find(pc, b[i].idx);

            /* Clean only when no page table maps it any more: a mapped page may be written again unseen. */
            if (cp && cp->phys == b[i].phys && cp->dirty && get_frame_refcount(cp->phys) == 1) {
                cp->dirty = false;
                pc->ndirty--;
            }
        }
        spinlock_release_irqrestore(&pc->lock, fl);
    }
    mutex_unlock(&pc->flush_lock);
}

void mc_flush(struct inode *ino) {
    struct pcache *pc = ino ? __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE) : NULL;

    if (!pc || !__atomic_load_n(&pc->ndirty, __ATOMIC_ACQUIRE)) return;
    __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);
    flush_pc(pc);
    maps_put(pc);
}

void mc_flush_all(void) {
    static uint32_t gen;
    uint32_t mine = __atomic_add_fetch(&gen, 1, __ATOMIC_RELAXED);

    for (;;) {
        struct pcache *pc;

        uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
        for (pc = g_pcs; pc; pc = pc->next)
            if (pc->ndirty && pc->flush_gen != mine) break;
        if (pc) {
            pc->flush_gen = mine;
            __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);        /* pinned until it is done */
        }
        spinlock_release_irqrestore(&g_pc_lock, fl);
        if (!pc) return;
        flush_pc(pc);
        maps_put(pc);
    }
}

bool mc_has_dirty(const struct inode *ino) {
    struct pcache *pc = ino ? __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE) : NULL;

    return pc && __atomic_load_n(&pc->ndirty, __ATOMIC_ACQUIRE);
}

void mc_before_io(struct file *f) {
    if (mc_has_dirty(f->vnode->inode)) mc_flush(f->vnode->inode);
}

/* ---- coherence with read, write and truncate ----------------------------------------------------------------------- */

void mc_after_write(struct file *f, uint64_t pos, int64_t n) {
    struct inode *ino = f->vnode->inode;
    struct pcache *pc = ino ? __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE) : NULL;

    if (!pc || n <= 0 || !__atomic_load_n(&pc->npages, __ATOMIC_RELAXED)) return;      /* a hint: looked at without the lock */
    for (uint64_t idx = pos >> 12; idx <= (pos + (uint64_t)n - 1) >> 12; idx++) {
        struct cpage *cp;
        uintptr_t phys = 0;
        file_t *rf;

        uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
        cp = cp_find(pc, idx);
        if (cp) {
            rf = pc->rf;
            if (rf) {
                __atomic_add_fetch(&pc->nmaps, 1, __ATOMIC_ACQ_REL);     /* rf stays open while the page is read again */
                get_frame(cp->phys);
                phys = cp->phys;
            } else {                                            /* nothing maps it: forget the page, it is read again later */
                uintptr_t old = cp->phys;

                cp_unlink(pc, cp);
                spinlock_release_irqrestore(&pc->lock, fl);
                kfree(cp);
                put_frame(old);
                continue;
            }
        }
        spinlock_release_irqrestore(&pc->lock, fl);
        if (!phys) continue;
        uint64_t size = file_size(rf);
        uint8_t *v = phys_to_virt(phys);
        size_t len = (idx << 12) >= size ? 0 : (size - (idx << 12) < PAGE_SIZE ? (size_t)(size - (idx << 12)) : PAGE_SIZE);

        if (len) rf->vnode->fs_driver->read(rf->vnode, (off_t)(idx << 12), v, len);
        if (len < PAGE_SIZE) memset(v + len, 0, PAGE_SIZE - len);
        maps_put(pc);
        put_frame(phys);
    }
}

void mc_rmap_add(struct inode *ino, struct vma_struct *v) {
    struct pcache *pc = ino->pc;
    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);

    v->rm_prev = NULL;
    v->rm_next = pc->vmas;
    if (pc->vmas) pc->vmas->rm_prev = v;
    pc->vmas = v;
    pc->nvmas++;
    spinlock_release_irqrestore(&pc->lock, fl);
}

void mc_rmap_del(struct inode *ino, struct vma_struct *v) {
    struct pcache *pc = ino->pc;
    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);

    if (v->rm_prev) v->rm_prev->rm_next = v->rm_next; else pc->vmas = v->rm_next;
    if (v->rm_next) v->rm_next->rm_prev = v->rm_prev;
    v->rm_next = v->rm_prev = NULL;
    pc->nvmas--;
    spinlock_release_irqrestore(&pc->lock, fl);
}

int mc_peek_page(struct inode *ino, uint64_t idx, uintptr_t *phys) {
    struct pcache *pc = ino->pc;
    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    struct cpage *cp = cp_find(pc, idx);

    if (cp) {
        get_frame(cp->phys);
        *phys = cp->phys;
    }
    spinlock_release_irqrestore(&pc->lock, fl);
    return cp ? 0 : -ENOENT;
}

uintptr_t mc_page_phys(struct inode *ino, uint64_t idx) {
    struct pcache *pc = ino->pc;
    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    struct cpage *cp = cp_find(pc, idx);
    uintptr_t phys = cp ? cp->phys : 0;

    spinlock_release_irqrestore(&pc->lock, fl);
    return phys;
}

/* The file got shorter: the address spaces that map it lose the pages past the new end. The address spaces are found
 * through the VMA list (one reference each, taken under the cache's lock), then cleaned one by one. */
static void zap_mappers(struct pcache *pc, uint64_t first_gone) {
    mm_struct_t **mms;
    uint32_t n = 0, cap;

    uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
    cap = pc->nvmas;
    spinlock_release_irqrestore(&pc->lock, fl);
    if (!cap) return;
    cap += 8;                                                   /* VMAs added meanwhile are born after the truncation began */
    mms = kmalloc(cap * sizeof(*mms));
    if (!mms) return;
    fl = spinlock_acquire_irqsave(&pc->lock);
    for (struct vma_struct *v = pc->vmas; v && n < cap; v = v->rm_next) {
        bool seen = false;

        for (uint32_t i = 0; i < n; i++) seen |= mms[i] == v->vm_mm;
        if (!seen && mm_get_unless_zero(v->vm_mm)) mms[n++] = v->vm_mm;
    }
    spinlock_release_irqrestore(&pc->lock, fl);
    for (uint32_t i = 0; i < n; i++) {
        mm_zap_file(mms[i], pc->ino, first_gone);
        mm_put(mms[i]);
    }
    kfree(mms);
}

void mc_truncate(struct inode *ino, uint64_t size) {
    struct pcache *pc = ino ? __atomic_load_n(&ino->pc, __ATOMIC_ACQUIRE) : NULL;

    if (!pc || (!pc->npages && !pc->nvmas)) return;
    uint64_t first_gone = (size + PAGE_SIZE - 1) >> 12;

    zap_mappers(pc, first_gone);

    for (;;) {
        uintptr_t old;
        struct cpage *cp;

        uintptr_t fl = spinlock_acquire_irqsave(&pc->lock);
        cp = cp_find_ge(pc, first_gone);
        if (!cp) {
            if (size & (PAGE_SIZE - 1)) {                       /* the tail of the page that holds the new end reads as zeros */
                struct cpage *last = cp_find(pc, size >> 12);

                if (last) memset((uint8_t *)phys_to_virt(last->phys) + (size & (PAGE_SIZE - 1)), 0, PAGE_SIZE - (size & (PAGE_SIZE - 1)));
            }
            spinlock_release_irqrestore(&pc->lock, fl);
            return;
        }
        old = cp->phys;
        cp_unlink(pc, cp);
        spinlock_release_irqrestore(&pc->lock, fl);
        kfree(cp);
        put_frame(old);
    }
}

void mc_free(struct inode *ino) {
    struct pcache *pc = ino->pc;

    if (!pc) return;
    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
    for (struct pcache **pp = &g_pcs; *pp; pp = &(*pp)->next)
        if (*pp == pc) { *pp = pc->next; break; }
    spinlock_release_irqrestore(&g_pc_lock, fl);
    ino->pc = NULL;
    for (struct cpage *cp; (cp = cp_find_ge(pc, 0)) != NULL;) {
        uintptr_t old = cp->phys;

        cp_unlink(pc, cp);
        kfree(cp);
        put_frame(old);
    }
    kfree(pc);
}

size_t mc_shrink(size_t want) {
    size_t freed = 0;

    uintptr_t fl = spinlock_acquire_irqsave(&g_pc_lock);
    for (struct pcache *pc = g_pcs; pc && freed < want; pc = pc->next) {
        spinlock_acquire(&pc->lock);
        for (struct cpage *cp = cp_find_ge(pc, 0), *nx; cp && freed < want; cp = nx) {
            nx = cp_next(cp);
            if (cp->dirty || get_frame_refcount(cp->phys) != 1) continue;
            uintptr_t old = cp->phys;

            cp_unlink(pc, cp);
            kfree(cp);
            put_frame(old);
            freed++;
        }
        spinlock_release(&pc->lock);
    }
    spinlock_release_irqrestore(&g_pc_lock, fl);
    return freed;
}

size_t mc_pages(void) { return __atomic_load_n(&g_total_pages, __ATOMIC_RELAXED); }
