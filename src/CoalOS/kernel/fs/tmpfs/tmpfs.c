/**
 * @file tmpfs.c
 * @brief tmpfs: regular files (sparse, in 4 KiB pages), directories, symbolic links, hard links, FIFOs, device
 *        nodes and socket nodes, with modes, owners, nanosecond times and a size limit.
 *
 * The dentries are the directory: every name is pinned in the dentry tree, so lookup needs no file system
 * call and readdir walks the child list. File data lives in a three-level radix tree of pages that is filled
 * on write; a hole reads as zeros and costs nothing. Page counts are charged against the mount's size=
 * limit. Directory sizes follow Linux (20 bytes per entry), so stat reports what a program expects.
 *
 * Locking: the namespace operations run with the parent directory's inode lock held by the VFS; file data and
 * size are guarded by the file's own inode lock; the counters of the mount use atomics.
 */
#include <kernel/cpu/linux_abi.h>
#include <kernel/fs/tmpfs.h>
#include "../vfs/vfs_internal.h"
#include <kernel/fs/vfs/pipe.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/lib/string.h>

#define TMPFS_MAGIC     0x01021994
#define PAGE            4096u
#define RX              512u                    /* slots per radix node */
#define RX_BITS         9
#define MAX_PAGES       (1ull << (3 * RX_BITS))
#define BOGO_DIRENT     20                      /* what Linux counts for one directory entry */
#define LINK_MAX        65000u

struct tmpfs_info {
    uint64_t max_pages;                         /* 0: unlimited */
    uint64_t used_pages;
    uint64_t max_inodes, nr_inodes;
    struct inode *root;
};

struct tmp_file {                               /* priv of a regular file */
    void   **root;
    uint64_t pages;                             /* data pages allocated */
    uint64_t high;                              /* one past the highest page index ever allocated */
    uint32_t lazy_token;                        /* context mount file (ctxfs.c): the agent's token, 0 when not lazy */
    volatile uint8_t lazy;                      /* 0 not lazy, 1 stub, 2 data requested, 3 filled, 4 the agent failed */
    volatile int lazy_err;                      /* errno of the failure (state 4) */
};

static const struct inode_ops tmpfs_iops;
static vfs_driver_t tmpfs_driver;

static struct tmpfs_info *info_of(const struct inode *i) { return i->sb->ctx; }

/* ---- page tree --------------------------------------------------------------------- */

static void *zalloc_page(void) {
    void *p = kmalloc(PAGE);

    if (p) memset(p, 0, PAGE);
    return p;
}

/* The slot for page idx; with create the missing nodes are allocated. */
static void **rx_slot(struct tmp_file *f, uint64_t idx, bool create) {
    void **n = f->root;

    if (idx >= MAX_PAGES) return NULL;                  /* beyond the tree: the index would wrap onto a low page */
    if (!n) {
        if (!create || !(n = f->root = zalloc_page())) return NULL;
    }
    for (int shift = 2 * RX_BITS; shift > 0; shift -= RX_BITS) {
        void **slot = &n[(idx >> shift) & (RX - 1)];

        if (!*slot) {
            if (!create || !(*slot = zalloc_page())) return NULL;
        }
        n = *slot;
    }
    return &n[idx & (RX - 1)];
}

static bool charge(struct tmpfs_info *t) {
    if (t->max_pages && __atomic_load_n(&t->used_pages, __ATOMIC_RELAXED) >= t->max_pages) return false;
    __atomic_add_fetch(&t->used_pages, 1, __ATOMIC_RELAXED);
    return true;
}

/* The data page idx of the file, allocated and charged if missing; NULL when out of space. */
static uint8_t *file_page(struct inode *i, uint64_t idx, bool create) {
    struct tmp_file *f = i->priv;
    void **slot = rx_slot(f, idx, create);

    if (!slot) return NULL;
    if (!*slot && create) {
        if (!charge(info_of(i))) return NULL;
        if (!(*slot = zalloc_page())) { __atomic_sub_fetch(&info_of(i)->used_pages, 1, __ATOMIC_RELAXED); return NULL; }
        f->pages++;
        if (idx + 1 > f->high) f->high = idx + 1;
    }
    return *slot;
}

static void free_pages_range(struct inode *i, uint64_t from, uint64_t to) {
    struct tmp_file *f = i->priv;

    if (!f->root) return;
    if (to > f->high) to = f->high;
    for (uint64_t idx = from; idx < to && f->pages; idx++) {
        void **slot = rx_slot(f, idx, false);

        if (!slot) { idx |= RX - 1; continue; }         /* the whole node is absent: skip its 512 pages */
        if (*slot) {
            kfree(*slot);
            *slot = NULL;
            f->pages--;
            __atomic_sub_fetch(&info_of(i)->used_pages, 1, __ATOMIC_RELAXED);
        }
    }
}

static void free_tree(void **n, int level) {
    if (!n) return;
    if (level > 0)
        for (unsigned k = 0; k < RX; k++) free_tree(n[k], level - 1);
    kfree(n);
}

/* ---- inodes ----------------------------------------------------------------------- */

static struct inode *new_inode(struct inode *dir, uint32_t mode, uint32_t rdev) {
    struct tmpfs_info *t = info_of(dir);
    struct inode *i;

    if (t->max_inodes && __atomic_load_n(&t->nr_inodes, __ATOMIC_RELAXED) >= t->max_inodes) return NULL;
    i = inode_alloc(dir->sb, &tmpfs_iops, mode);
    if (!i) return NULL;
    if (S_ISREG(mode)) {
        i->priv = kmalloc(sizeof(struct tmp_file));
        if (!i->priv) { kfree(i); return NULL; }
        memset(i->priv, 0, sizeof(struct tmp_file));
    }
    i->uid = fs_uid();
    i->gid = fs_gid();
    if (dir->mode & S_ISGID) {                          /* a setgid directory hands its group down */
        i->gid = dir->gid;
        if (S_ISDIR(mode)) i->mode |= S_ISGID;
    }
    i->rdev = rdev;
    if (S_ISDIR(mode)) { i->nlink = 2; i->size = 2 * BOGO_DIRENT; }
    __atomic_add_fetch(&t->nr_inodes, 1, __ATOMIC_RELAXED);
    return i;
}

static void tmpfs_evict(struct inode *i) {
    struct tmpfs_info *t = info_of(i);

    if (S_ISREG(i->mode)) {
        struct tmp_file *f = i->priv;

        if (f->lazy_token) ctxfs_forget(f->lazy_token);
        free_pages_range(i, 0, MAX_PAGES);
        free_tree(f->root, 2);
        kfree(f);
    } else if (S_ISLNK(i->mode)) {
        kfree(i->priv);
    }
    __atomic_sub_fetch(&t->nr_inodes, 1, __ATOMIC_RELAXED);
    if (i == t->root) kfree(t);                         /* the root goes last */
}

static void dir_changed(struct inode *dir, int delta) {
    dir->size += delta * BOGO_DIRENT;
    inode_touch(dir, true);
}

/* Links a new inode in under d and charges the directory. */
static void add_entry(struct inode *dir, struct dentry *d, struct inode *i) {
    d_instantiate(d, i, true);
    dir_changed(dir, 1);
}

static int tmpfs_create(struct inode *dir, struct dentry *d, mode_t mode) {
    struct inode *i = new_inode(dir, mode, 0);

    if (!i) return -ENOSPC;
    add_entry(dir, d, i);
    return 0;
}

static int tmpfs_mkdir(struct inode *dir, struct dentry *d, mode_t mode) {
    struct inode *i;

    if (dir->nlink >= LINK_MAX) return -EMLINK;
    i = new_inode(dir, mode, 0);
    if (!i) return -ENOSPC;
    dir->nlink++;
    add_entry(dir, d, i);
    return 0;
}

static int tmpfs_mknod(struct inode *dir, struct dentry *d, mode_t mode, uint32_t rdev) {
    struct inode *i = new_inode(dir, mode, S_ISCHR(mode) || S_ISBLK(mode) ? rdev : 0);

    if (!i) return -ENOSPC;
    add_entry(dir, d, i);
    return 0;
}

static int tmpfs_symlink(struct inode *dir, struct dentry *d, const char *target) {
    size_t len = strlen(target);
    struct inode *i = new_inode(dir, S_IFLNK | 0777, 0);

    if (!i) return -ENOSPC;
    i->priv = kmalloc(len + 1);
    if (!i->priv) { iput(i); return -ENOSPC; }
    memcpy(i->priv, target, len + 1);
    i->size = (int64_t)len;
    add_entry(dir, d, i);
    return 0;
}

static int tmpfs_link(struct dentry *old, struct inode *dir, struct dentry *d) {
    struct inode *i = old->inode;

    i->nlink++;
    inode_touch(i, false);
    add_entry(dir, d, iget(i));
    return 0;
}

static int tmpfs_unlink(struct inode *dir, struct dentry *d) {
    struct inode *i = d->inode;

    i->nlink--;
    inode_touch(i, false);
    dir_changed(dir, -1);
    return 0;
}

static int tmpfs_rmdir(struct inode *dir, struct dentry *d) {
    struct inode *i = d->inode;

    if (d->child) return -ENOTEMPTY;
    i->nlink = 0;
    inode_touch(i, false);
    dir->nlink--;
    dir_changed(dir, -1);
    return 0;
}

static int tmpfs_rename(struct inode *odir, struct dentry *od, struct inode *ndir, struct dentry *nd, unsigned flags) {
    struct inode *oi = od->inode, *ni = nd->inode;      /* ni: the victim, or NULL for a name that is free */

    if (flags & RENAME_EXCHANGE) {
        if (S_ISDIR(oi->mode) != S_ISDIR(ni->mode) && odir != ndir) {
            int d = S_ISDIR(oi->mode) ? 1 : -1;         /* directories moving between parents move a ".." link */
            ndir->nlink += d;
            odir->nlink -= d;
        }
        inode_touch(oi, false);
        inode_touch(ni, false);
        inode_touch(odir, true);
        inode_touch(ndir, true);
        return 0;
    }
    if (ni) {
        ni->nlink = S_ISDIR(ni->mode) ? 0 : ni->nlink - 1;
        inode_touch(ni, false);
        if (S_ISDIR(ni->mode)) ndir->nlink--;
        dir_changed(ndir, -1);
    }
    if (S_ISDIR(oi->mode) && odir != ndir) { odir->nlink--; ndir->nlink++; }
    dir_changed(odir, -1);
    dir_changed(ndir, 1);
    inode_touch(oi, false);
    return 0;
}

static int tmpfs_readlink(struct dentry *d, char *buf, size_t size) {
    size_t n = (size_t)d->inode->size;

    if (n > size) n = size;
    memcpy(buf, d->inode->priv, n);
    return (int)n;
}

static int tmpfs_getattr(struct dentry *d, struct kstat *st) {
    struct inode *i = d->inode;

    inode_getattr(i, st);
    if (S_ISREG(i->mode)) st->st_blocks = (int64_t)((struct tmp_file *)i->priv)->pages * (PAGE / 512);
    else if (S_ISDIR(i->mode) || S_ISLNK(i->mode)) st->st_blocks = 0;
    return 0;
}

static int tmpfs_setattr(struct dentry *d, const struct iattr *ia) {
    struct inode *i = d->inode;

    if (ia->valid & ATTR_MODE) i->mode = (i->mode & S_IFMT) | (ia->mode & 07777);
    if (ia->valid & ATTR_UID) i->uid = ia->uid;
    if (ia->valid & ATTR_GID) i->gid = ia->gid;
    if (ia->valid & ATTR_ATIME) i->atime = ia->atime;
    if (ia->valid & ATTR_MTIME) i->mtime = ia->mtime;
    inode_touch(i, false);
    return 0;
}

static int tmpfs_open(struct dentry *d, int flags, vnode_t *v) {
    struct inode *i = d->inode;

    switch (i->mode & S_IFMT) {
    case S_IFREG: {
        struct tmp_file *f = i->priv;

        if (f->lazy_token && f->lazy != 3) {            /* a stub of a context mount: nothing of the old data is needed to truncate it */
            if ((flags & O_TRUNC) && (flags & O_ACCMODE) != O_RDONLY) {
                f->lazy = 3;
            } else {
                int rc = ctxfs_fetch(i, f->lazy_token, &f->lazy, &f->lazy_err);

                if (rc) return rc;
            }
        }
        v->type = S_IFREG;
        return 0;
    }
    case S_IFDIR: v->type = i->mode & S_IFMT; return 0;
    case S_IFCHR: return devfs_open_rdev(i->rdev, v);
    case S_IFIFO: return pipe_fifo_open(i, flags, v);
    case S_IFLNK: return -ELOOP;
    default:      return -ENXIO;
    }
}

/* ---- lazy files (see ctxfs.c) ----------------------------------------------------------- */

int tmpfs_lazy_mark(struct inode *i, uint32_t token, int64_t size) {
    struct tmp_file *f = i->priv;

    if (i->ops != &tmpfs_iops || !S_ISREG(i->mode) || size < 0) return -EINVAL;
    mutex_lock(&i->lock);
    if (f->pages || f->lazy_token) { mutex_unlock(&i->lock); return -EBUSY; }
    f->lazy_token = token;
    f->lazy = 1;
    i->size = size;
    mutex_unlock(&i->lock);
    return 0;
}

void tmpfs_lazy_clear(struct inode *i) {
    struct tmp_file *f = i->priv;

    mutex_lock(&i->lock);
    f->lazy_token = 0;
    f->lazy = 0;
    mutex_unlock(&i->lock);
}

int tmpfs_lazy_fill(struct inode *i, uint64_t off, const void *data, size_t len) {
    struct tmp_file *f = i->priv;
    size_t done = 0;

    if (i->ops != &tmpfs_iops || !f->lazy_token) return -EINVAL;
    mutex_lock(&i->lock);
    if ((int64_t)(off + len) > i->size) { mutex_unlock(&i->lock); return -EINVAL; }
    while (done < len) {
        uint64_t idx = (off + done) / PAGE;
        size_t po = (size_t)((off + done) % PAGE), n = MIN(len - done, PAGE - po);
        uint8_t *pg = file_page(i, idx, true);

        if (!pg) { mutex_unlock(&i->lock); return -ENOSPC; }
        memcpy(pg + po, (const uint8_t *)data + done, n);
        done += n;
    }
    mutex_unlock(&i->lock);
    return 0;
}

void tmpfs_lazy_finish(struct inode *i, int err) {
    struct tmp_file *f = i->priv;

    if (f->lazy == 2) {
        f->lazy_err = err;
        f->lazy = err ? 4 : 3;
    }
}

/* Every file somebody waits for fails with err (the agent went away). */
bool tmpfs_lazy_waiting(struct inode *i) {
    return S_ISREG(i->mode) && i->ops == &tmpfs_iops && ((struct tmp_file *)i->priv)->lazy == 2;
}

static const struct inode_ops tmpfs_iops = {
    .create = tmpfs_create, .mkdir = tmpfs_mkdir, .mknod = tmpfs_mknod, .symlink = tmpfs_symlink,
    .link = tmpfs_link, .unlink = tmpfs_unlink, .rmdir = tmpfs_rmdir, .rename = tmpfs_rename,
    .readlink = tmpfs_readlink, .getattr = tmpfs_getattr, .setattr = tmpfs_setattr, .open = tmpfs_open,
    .evict = tmpfs_evict,
};

/* ---- file data ------------------------------------------------------------------------ */

static ssize_t tmpfs_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct inode *i = v->inode;
    size_t done = 0;

    mutex_lock(&i->lock);
    if (pos >= i->size) { mutex_unlock(&i->lock); return 0; }
    if ((int64_t)len > i->size - pos) len = (size_t)(i->size - pos);
    while (done < len) {
        uint64_t idx = (uint64_t)(pos + (off_t)done) / PAGE;
        size_t off = (size_t)(pos + (off_t)done) % PAGE, n = MIN(len - done, PAGE - off);
        uint8_t *pg = file_page(i, idx, false);

        if (pg) memcpy((uint8_t *)buf + done, pg + off, n); else memset((uint8_t *)buf + done, 0, n);
        done += n;
    }
    if (i->atime.sec < i->mtime.sec || (i->atime.sec == i->mtime.sec && i->atime.nsec <= i->mtime.nsec)) ktime_now(&i->atime);
    mutex_unlock(&i->lock);
    return (ssize_t)done;
}

static ssize_t tmpfs_write(vnode_t *v, off_t pos, const void *buf, size_t len) {
    struct inode *i = v->inode;
    size_t done = 0;

    if (!len) return 0;
    mutex_lock(&i->lock);
    while (done < len) {
        uint64_t idx = (uint64_t)(pos + (off_t)done) / PAGE;
        size_t off = (size_t)(pos + (off_t)done) % PAGE, n = MIN(len - done, PAGE - off);
        uint8_t *pg = file_page(i, idx, true);

        if (!pg) break;
        memcpy(pg + off, (const uint8_t *)buf + done, n);
        done += n;
    }
    if (done) {
        if (pos + (off_t)done > i->size) i->size = pos + (off_t)done;
        if (!capable(CAP_FSETID)) i->mode &= ~(uint32_t)(S_ISUID | ((i->mode & 0010) ? S_ISGID : 0));
        inode_touch(i, true);
    }
    mutex_unlock(&i->lock);
    return done ? (ssize_t)done : -ENOSPC;
}

static int tmpfs_truncate(vnode_t *v, off_t len) {
    struct inode *i = v->inode;

    mutex_lock(&i->lock);
    if (len < i->size) {
        free_pages_range(i, ((uint64_t)len + PAGE - 1) / PAGE, MAX_PAGES);
        if (len % PAGE) {
            uint8_t *pg = file_page(i, (uint64_t)len / PAGE, false);

            if (pg) memset(pg + len % PAGE, 0, PAGE - (size_t)(len % PAGE));
        }
    }
    i->size = len;
    inode_touch(i, true);
    mutex_unlock(&i->lock);
    return 0;
}

static int tmpfs_fallocate(vnode_t *v, int mode, off_t off, off_t len) {
    struct inode *i = v->inode;
    off_t end;
    int rc = 0;

    if (off < 0 || len <= 0) return -EINVAL;
    if (off > (off_t)(i->sb->maxbytes) || len > (off_t)(i->sb->maxbytes) - off) return -EFBIG;     /* also: off + len must not wrap */
    end = off + len;
    if (mode & ~(FALLOC_FL_KEEP_SIZE | FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) return -EOPNOTSUPP;
    if ((mode & FALLOC_FL_PUNCH_HOLE) && (!(mode & FALLOC_FL_KEEP_SIZE) || (mode & FALLOC_FL_ZERO_RANGE))) return -EOPNOTSUPP;
    mutex_lock(&i->lock);
    if (mode & (FALLOC_FL_PUNCH_HOLE | FALLOC_FL_ZERO_RANGE)) {
        off_t stop = (mode & FALLOC_FL_PUNCH_HOLE) && end > i->size ? i->size : end;

        for (off_t p = off; p < stop;) {
            uint64_t idx = (uint64_t)p / PAGE;
            size_t o = (size_t)p % PAGE, n = (size_t)MIN((off_t)(PAGE - o), stop - p);

            if (o == 0 && n == PAGE) free_pages_range(i, idx, idx + 1);
            else { uint8_t *pg = file_page(i, idx, false); if (pg) memset(pg + o, 0, n); }
            p += (off_t)n;
        }
    } else {
        for (uint64_t idx = (uint64_t)off / PAGE; idx <= (uint64_t)(end - 1) / PAGE; idx++) {
            if (!file_page(i, idx, true)) { rc = -ENOSPC; break; }
            if (!(idx & 0xff) && signal_pending()) { rc = -EINTR; break; }
        }
    }
    if (rc == 0 && !(mode & FALLOC_FL_KEEP_SIZE) && !(mode & FALLOC_FL_PUNCH_HOLE) && end > i->size) i->size = end;
    if (rc == 0) inode_touch(i, true);
    mutex_unlock(&i->lock);
    return rc;
}

/* d_type of a directory entry */
static uint8_t dtype_of(uint32_t mode) {
    switch (mode & S_IFMT) {
    case S_IFDIR: return DT_DIR;
    case S_IFREG: return DT_REG;
    case S_IFLNK: return DT_LNK;
    case S_IFCHR: return DT_CHR;
    case S_IFBLK: return DT_BLK;
    case S_IFIFO: return DT_FIFO;
    case S_IFSOCK: return DT_SOCK;
    default: return DT_UNKNOWN;
    }
}

static int tmpfs_readdir(vnode_t *v, off_t *pos, struct vfs_dirent *out) {
    struct dentry *d = v->dentry;
    uint64_t cookie = (uint64_t)*pos;

    if (cookie < 2) {
        struct dentry *par = d->parent ? d->parent : d;

        strcpy(out->name, cookie == 0 ? "." : "..");
        out->ino = (cookie == 0 ? d : par)->inode->ino;
        out->type = DT_DIR;
        (*pos)++;
        return 1;
    }
    for (;;) {
        struct dentry *c;
        int rc = 0;
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

        for (c = d->child; c && c->seq + 2 <= cookie; c = c->sib_next) { }
        if (c && c->inode) {
            strncpy(out->name, c->name, VFS_NAME_MAX);
            out->name[VFS_NAME_MAX] = '\0';
            out->ino = c->inode->ino;
            out->type = dtype_of(c->inode->mode);
            *pos = (off_t)(c->seq + 2);
            rc = 1;
        }
        spinlock_release_irqrestore(&dcache_lock, fl);
        return rc;
    }
}

/* ---- the file system ------------------------------------------------------------------------ */

static int tmpfs_statfs(void *ctx, struct kstatfs *st) {
    struct tmpfs_info *t = ctx;
    uint64_t used = __atomic_load_n(&t->used_pages, __ATOMIC_RELAXED);

    st->f_bsize = st->f_frsize = PAGE;
    st->f_blocks = t->max_pages ? t->max_pages : used;
    st->f_bfree = st->f_bavail = t->max_pages ? t->max_pages - MIN(used, t->max_pages) : 0;
    st->f_files = t->max_inodes ? t->max_inodes : t->nr_inodes;
    st->f_ffree = t->max_inodes ? t->max_inodes - MIN(t->nr_inodes, t->max_inodes) : 0;
    return 0;
}

/* A number with an optional k, m or g suffix; *pct is set for "N%". */
static uint64_t parse_num(const char *s, bool *pct) {
    uint64_t v = 0;

    while (*s >= '0' && *s <= '9') v = v * 10 + (uint64_t)(*s++ - '0');
    *pct = *s == '%';
    switch (*s) {
    case 'k': case 'K': return v << 10;
    case 'm': case 'M': return v << 20;
    case 'g': case 'G': return v << 30;
    default: return v;
    }
}

static struct inode *tmpfs_mount(struct super_block *sb, const char *device, const char *opts) {
    struct tmpfs_info *t = kmalloc(sizeof(*t));
    uint64_t ram = buddy_total_pages(ZONE_LOW) + buddy_total_pages(ZONE_HIGH);
    uint32_t mode = 01777, uid = 0, gid = 0;
    struct inode *root;
    char buf[48];

    (void)device;
    if (!t) return NULL;
    memset(t, 0, sizeof(*t));
    t->max_pages = ram / 2;
    sb->ctx = t;
    sb->maxbytes = (MAX_PAGES - 1) * PAGE;
    if (opts) {
        strncpy(buf, opts, sizeof(buf) - 1);
        buf[sizeof(buf) - 1] = '\0';
        for (char *p = buf; p && *p;) {
            char *next = strchr(p, ',');
            bool pct;

            if (next) *next++ = '\0';
            if (!strncmp(p, "size=", 5)) {
                uint64_t v = parse_num(p + 5, &pct);

                t->max_pages = pct ? ram * v / 100 : (v + PAGE - 1) / PAGE;
                if (!t->max_pages) t->max_pages = ram / 2;      /* size=0 is not "unlimited" here: one mount must not take all memory */
            } else if (!strncmp(p, "nr_inodes=", 10)) {
                t->max_inodes = parse_num(p + 10, &pct);
            } else if (!strncmp(p, "mode=", 5)) {
                mode = 0;
                for (const char *q = p + 5; *q >= '0' && *q <= '7'; q++) mode = mode * 8 + (uint32_t)(*q - '0');
                mode &= 07777;
            } else if (!strncmp(p, "uid=", 4)) {
                uid = (uint32_t)parse_num(p + 4, &pct);
            } else if (!strncmp(p, "gid=", 4)) {
                gid = (uint32_t)parse_num(p + 4, &pct);
            }
            p = next;
        }
    }
    root = inode_alloc(sb, &tmpfs_iops, S_IFDIR | mode);
    if (!root) { kfree(t); sb->ctx = NULL; return NULL; }
    root->nlink = 2;
    root->size = 2 * BOGO_DIRENT;
    root->uid = uid;
    root->gid = gid;
    t->root = root;
    t->nr_inodes = 1;
    return root;
}

/* Unmount: unpin every name, leaves first, so the dentries and inodes can go. */
static void tmpfs_kill(struct super_block *sb) {
    struct dentry *d;

    for (;;) {
        d = sb->root;
        while (d->child) d = d->child;
        if (d == sb->root) break;
        dget(d);
        d_delete(d);
        dput(d);
    }
}

static vfs_driver_t tmpfs_driver = {
    .fs_name = "tmpfs",
    .magic = TMPFS_MAGIC,
    .sb_flags = SB_PINNED | SB_XATTR,
    .statfs = tmpfs_statfs,
    .mount_native = tmpfs_mount,
    .kill_sb = tmpfs_kill,
    .read = tmpfs_read,
    .write = tmpfs_write,
    .truncate = tmpfs_truncate,
    .fallocate = tmpfs_fallocate,
    .readdir = tmpfs_readdir,
};

int tmpfs_init(void) { return vfs_register_driver(&tmpfs_driver); }
