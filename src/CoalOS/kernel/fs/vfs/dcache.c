/**
 * @file dcache.c
 * @brief Inodes and dentries: allocation, reference counting, the name hash and the unused-dentry cache.
 *
 * A dentry with no references stays findable on an LRU list (unless its file system asks otherwise), so a
 * path of a slow file system is looked up once, not once per open. A dentry holds a reference on its parent;
 * only leaves can therefore be unused, and freeing one may free a chain of parents.
 */
#include "vfs_internal.h"
#include <kernel/fs/vfs/cachestat.h>
#include <kernel/memory/mapcache.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/paging.h>
#include <kernel/core/cmdline.h>
#include <kernel/lib/string.h>

#define HASH_MIN    512u
#define LRU_MIN     1024u
#define LRU_CAP     (1u << 20)
#define LRU_SHARE   32u         /* the unused dentries and their inodes may take about this fraction of low memory */
#define WALK_MAX    64u         /* components that d_walk_cached passes with the lock held */
#define ENTRY_BYTES 768u        /* one of them on ext2 (dentry, name, inode, the driver's part): 650 measured */

spinlock_t dcache_lock;
static struct dentry *hash_small[HASH_MIN];
static struct dentry **hash_tab = hash_small;
static unsigned hash_size = HASH_MIN;           /* a power of two */
static struct dentry *lru_head, *lru_tail;
static unsigned lru_count, lru_max = LRU_MIN;
static uint64_t seq_counter;
struct cachestat g_cs_dentry;

void ktime_now(struct ktime *t) {
    uint64_t ns = clock_realtime_ns();

    t->sec = (int64_t)(ns / 1000000000u);
    t->nsec = (int64_t)(ns % 1000000000u);
}

/* Sizes the unused list and the hash by the machine's memory. A tree with more files than the list holds is looked
 * up in its directories again on every pass over it (and its inodes are read again), so a fixed 1024 made every walk
 * of a source tree a cold one. coal.dcache=N sets the length of the list instead (tests that want inodes to leave
 * memory early: a short list drops a file's inode soon after its last close). Runs before the first dentry exists. */
void dcache_init(void) {
    uint64_t want = (uint64_t)buddy_total_pages(ZONE_LOW) * PAGE_SIZE / LRU_SHARE / ENTRY_BYTES, n;
    unsigned buckets = HASH_MIN;
    struct dentry **tab;
    char v[12];

    spinlock_init(&dcache_lock);
    if (cmdline_get("coal.dcache", 0, v, sizeof v) && cmdline_number(v, NULL, &n) && n) {
        lru_max = (unsigned)MIN(n, LRU_CAP);
        return;
    }
    want = MIN(want, LRU_CAP);
    if (want <= LRU_MIN) return;
    while (buckets < want / 2) buckets *= 2;
    tab = kmalloc(buckets * sizeof(*tab));
    if (!tab) return;                                   /* the small table and the small list still work */
    memset(tab, 0, buckets * sizeof(*tab));
    hash_tab = tab;
    hash_size = buckets;
    lru_max = (unsigned)want;
}

/* ---- inodes ----------------------------------------------------------------- */

struct inode *inode_alloc(struct super_block *sb, const struct inode_ops *ops, uint32_t mode) {
    struct inode *i = kmalloc(sizeof(*i));

    if (!i) return NULL;
    memset(i, 0, sizeof(*i));
    i->refs = 1;
    i->sb = sb;
    i->ops = ops;
    i->mode = mode;
    i->nlink = 1;
    i->ino = __atomic_add_fetch(&sb->next_ino, 1, __ATOMIC_RELAXED);
    ktime_now(&i->atime);
    i->mtime = i->ctime = i->atime;
    return i;
}

bool inode_unref(struct inode *i) {
    return __atomic_sub_fetch(&i->refs, 1, __ATOMIC_ACQ_REL) == 0;
}

void inode_destroy(struct inode *i) {
    if (i->ops && i->ops->evict) i->ops->evict(i);
    xattr_free(i);
    mc_free(i);
    kfree(i);
}

void iput(struct inode *i) {
    if (i && inode_unref(i)) inode_destroy(i);
}

void iput_settled(struct inode *i) {
    if (i && i->nlink == 0 && i->ops && i->ops->put_deleted) i->ops->put_deleted(i);
    else iput(i);
}

void inode_getattr(const struct inode *i, struct kstat *st) {
    st->st_dev = i->sb->dev;
    st->st_ino = i->ino;
    st->st_mode = i->mode;
    st->st_nlink = i->nlink;
    st->st_uid = i->uid;
    st->st_gid = i->gid;
    st->st_rdev = i->rdev;
    st->st_size = i->size;
    st->st_blksize = 4096;
    st->st_blocks = (i->size + 511) / 512;
    st->st_atime = i->atime.sec;  st->st_atime_nsec = i->atime.nsec;
    st->st_mtime = i->mtime.sec;  st->st_mtime_nsec = i->mtime.nsec;
    st->st_ctime = i->ctime.sec;  st->st_ctime_nsec = i->ctime.nsec;
}

void inode_touch(struct inode *i, bool mtime) {
    struct ktime now;

    ktime_now(&now);
    if (mtime) i->mtime = now;
    i->ctime = now;
}

/* ---- dentries ----------------------------------------------------------------- */

static uint32_t name_hash(const struct dentry *parent, const char *name, size_t len) {
    uint32_t h = (uint32_t)((uintptr_t)parent >> 4) * 2654435761u;

    while (len--) h = (h ^ (uint8_t)*name++) * 16777619u;
    return h;
}

static void lru_remove(struct dentry *d) {
    if (d->lru_prev) d->lru_prev->lru_next = d->lru_next; else lru_head = d->lru_next;
    if (d->lru_next) d->lru_next->lru_prev = d->lru_prev; else lru_tail = d->lru_prev;
    d->lru_next = d->lru_prev = NULL;
    d->flags &= ~D_LRU;
    lru_count--;
    g_cs_dentry.count = lru_count;
}

/* Takes d out of the hash, its parent's child list and the LRU. */
static void unhash_locked(struct dentry *d) {
    if (d->flags & D_LRU) lru_remove(d);
    if (!(d->flags & D_HASHED)) return;
    for (struct dentry **pp = &hash_tab[d->hash & (hash_size - 1)]; *pp; pp = &(*pp)->hnext)
        if (*pp == d) { *pp = d->hnext; break; }
    d->hnext = NULL;
    struct dentry *p = d->parent;
    if (d->sib_prev) d->sib_prev->sib_next = d->sib_next; else p->child = d->sib_next;
    if (d->sib_next) d->sib_next->sib_prev = d->sib_prev; else p->child_tail = d->sib_prev;
    d->sib_next = d->sib_prev = NULL;
    d->flags &= ~D_HASHED;
}

static void hash_locked(struct dentry *d) {
    struct dentry *p = d->parent;

    d->hash = name_hash(p, d->name, strlen(d->name));
    d->hnext = hash_tab[d->hash & (hash_size - 1)];
    hash_tab[d->hash & (hash_size - 1)] = d;
    d->seq = ++seq_counter;
    d->sib_prev = p->child_tail;
    d->sib_next = NULL;
    if (p->child_tail) p->child_tail->sib_next = d; else p->child = d;
    p->child_tail = d;
    d->flags |= D_HASHED;
}

struct dentry *d_alloc(struct dentry *parent, const char *name, size_t len) {
    struct dentry *d = kmalloc(sizeof(*d));
    char *n = kmalloc(len + 1);

    if (!d || !n) { kfree(d); kfree(n); return NULL; }
    memset(d, 0, sizeof(*d));
    memcpy(n, name, len);
    n[len] = '\0';
    d->name = n;
    d->refs = 1;
    d->parent = parent;
    if (parent) {
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
        parent->refs++;
        spinlock_release_irqrestore(&dcache_lock, fl);
        d->sb = parent->sb;
    }
    return d;
}

void d_instantiate(struct dentry *d, struct inode *i, bool pin) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    d->inode = i;
    if (!d->sb) d->sb = i->sb;
    if (d->parent) hash_locked(d);
    if (pin) { d->flags |= D_PIN; d->refs++; }
    spinlock_release_irqrestore(&dcache_lock, fl);
}

struct dentry *dget(struct dentry *d) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    if (d->flags & D_LRU) lru_remove(d);
    d->refs++;
    spinlock_release_irqrestore(&dcache_lock, fl);
    return d;
}

static void dentry_free(struct dentry *d) {
    iput(d->inode);
    kfree(d->name);
    kfree(d);
}

void dput(struct dentry *d) {
    while (d) {
        struct dentry *victim = NULL;
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

        if (--d->refs > 0) { spinlock_release_irqrestore(&dcache_lock, fl); return; }
        if ((d->flags & D_HASHED) && !(d->sb->flags & SB_NOCACHE) && d->inode) {
            d->lru_prev = lru_tail;
            d->lru_next = NULL;
            if (lru_tail) lru_tail->lru_next = d; else lru_head = d;
            lru_tail = d;
            d->flags |= D_LRU;
            g_cs_dentry.count = ++lru_count;
            if (lru_count > lru_max) { victim = lru_head; unhash_locked(victim); g_cs_dentry.evicted++; }
        } else {
            unhash_locked(d);
            victim = d;
        }
        spinlock_release_irqrestore(&dcache_lock, fl);
        if (!victim) return;
        d = victim->parent;
        dentry_free(victim);
    }
}

void d_delete(struct dentry *d) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    unhash_locked(d);
    if (d->flags & D_PIN) { d->flags &= ~D_PIN; d->refs--; }       /* the caller still holds its own */
    spinlock_release_irqrestore(&dcache_lock, fl);
}

struct dentry *d_lookup(struct dentry *parent, const char *name, size_t len) {
    uint32_t h = name_hash(parent, name, len);
    struct dentry *d;
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    for (d = hash_tab[h & (hash_size - 1)]; d; d = d->hnext) {
        if (d->hash == h && d->parent == parent && strlen(d->name) == len && !memcmp(d->name, name, len)) {
            if (d->flags & D_LRU) lru_remove(d);
            d->refs++;
            break;
        }
    }
    if (d) g_cs_dentry.hits++; else g_cs_dentry.misses++;
    spinlock_release_irqrestore(&dcache_lock, fl);
    return d;
}

/* The part of a path that needs nothing but this table: from *pp on, every component with another one behind it that is a
 * cached directory the caller may search, without a mount on it. *pp moves behind them, and the result is the directory
 * they lead to, with a reference, or NULL when there is no such component. The directories passed on the way are not
 * referenced: the lock is held from the first to the last. Looked up one at a time, with three rounds of the lock and four
 * counts each, they were a third of the instructions of a cp -a, whose paths are five to ten directories deep. */
struct dentry *d_walk_cached(struct dentry *from, const char **pp) {
    uint32_t uid = fs_uid(), gid = fs_gid();
    uint64_t caps = fs_caps();
    struct dentry *d = from;
    const char *p = *pp;
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    for (unsigned n = 0; n < WALK_MAX; n++) {               /* interrupts are off: a path of thousands goes in pieces */
        uint32_t h = (uint32_t)((uintptr_t)d >> 4) * 2654435761u;       /* name_hash() of a name that ends at a slash */
        const char *q = p, *next;
        struct dentry *c;
        size_t len;

        for (; *q && *q != '/'; q++) h = (h ^ (uint8_t)*q) * 16777619u;
        for (next = q; *next == '/'; next++) { }
        if (!*next) break;                                  /* the last component has rules of its own */
        len = (size_t)(q - p);
        if (len > VFS_NAME_MAX || (p[0] == '.' && (len == 1 || (len == 2 && p[1] == '.')))) break;
        if (!d_is_dir(d) || inode_permission_as(d->inode, MAY_EXEC, uid, gid, caps)) break;
        for (c = hash_tab[h & (hash_size - 1)]; c; c = c->hnext)
            if (c->hash == h && c->parent == d && !memcmp(c->name, p, len) && !c->name[len]) break;
        if (!c || c->mounted || !d_is_dir(c)) break;
        d = c;
        p = next;
        g_cs_dentry.hits++;
    }
    if (d != from) {
        if (d->flags & D_LRU) lru_remove(d);
        d->refs++;
    }
    spinlock_release_irqrestore(&dcache_lock, fl);
    *pp = p;
    return d != from ? d : NULL;
}

/* Re-parents d under np with the given name. name may be NULL to keep it. Caller holds the rename lock. */
static void rehash_as(struct dentry *d, struct dentry *np, char *name) {
    struct dentry *old = d->parent;
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    unhash_locked(d);
    if (np != old) np->refs++;
    d->parent = np;
    if (name) { char *o = d->name; d->name = name; name = o; }
    hash_locked(d);
    spinlock_release_irqrestore(&dcache_lock, fl);
    if (np != old) dput(old);
    kfree(name);
}

void d_move(struct dentry *d, struct dentry *np, const char *name) {
    size_t len = strlen(name);
    char *n = kmalloc(len + 1);

    if (!n) return;                                     /* the old name stays: the entry still resolves */
    memcpy(n, name, len + 1);
    rehash_as(d, np, n);
}

void d_exchange(struct dentry *a, struct dentry *b) {
    struct dentry *pa = a->parent, *pb = b->parent;
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
    char *na = a->name, *nb = b->name;

    unhash_locked(a);
    unhash_locked(b);
    a->parent = pb;
    b->parent = pa;
    a->name = nb;
    b->name = na;
    hash_locked(a);
    hash_locked(b);
    if (pa != pb) { pa->refs++; pb->refs++; }           /* each child now holds the other parent ... */
    spinlock_release_irqrestore(&dcache_lock, fl);
    if (pa != pb) { dput(pa); dput(pb); }               /* ... and gives up its old one: net zero */
}

/* Frees every unused dentry of sb (unmount). */
void dcache_purge_sb(struct super_block *sb) {
    for (;;) {
        struct dentry *d, *parent;
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

        for (d = lru_head; d && d->sb != sb; d = d->lru_next) { }
        if (d) unhash_locked(d);
        spinlock_release_irqrestore(&dcache_lock, fl);
        if (!d) return;
        parent = d->parent;
        dentry_free(d);
        dput(parent);
    }
}

/* Absolute path of p, built from the end of buf. -ENOENT if a component has been removed. */
int d_path(const struct path *p, char *buf, size_t size) {
    struct mount *m = p->mnt;
    struct dentry *d = p->dentry;
    size_t pos = size;
    int rc = 0;
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    if (pos) buf[--pos] = '\0';
    for (;;) {
        if (d == m->root) {
            if (!m->parent) break;
            d = m->mountpoint;
            m = m->parent;
            continue;
        }
        if (!(d->flags & D_HASHED)) { rc = -ENOENT; break; }
        size_t len = strlen(d->name);
        if (pos < len + 1) { rc = -ERANGE; break; }
        pos -= len;
        memcpy(buf + pos, d->name, len);
        buf[--pos] = '/';
        d = d->parent;
    }
    if (rc == 0 && pos == size - 1) {
        if (pos == 0) rc = -ERANGE; else buf[--pos] = '/';
    }
    spinlock_release_irqrestore(&dcache_lock, fl);
    if (rc) return rc;
    memmove(buf, buf + pos, size - pos);
    return (int)(size - pos);
}

void path_get(const struct path *p) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    p->mnt->refs++;
    spinlock_release_irqrestore(&dcache_lock, fl);
    dget(p->dentry);
}

void mnt_put(struct mount *m) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    m->refs--;
    spinlock_release_irqrestore(&dcache_lock, fl);
}

void path_put(struct path *p) {
    if (!p->mnt) return;
    dput(p->dentry);
    mnt_put(p->mnt);
    p->mnt = NULL;
    p->dentry = NULL;
}
