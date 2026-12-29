/**
 * @file vfs.c
 * @brief VFS core: driver registry, mount table, open files, and the namespace operations.
 *
 * Namespace operations follow the Linux rules for errors and ordering: names are resolved first (so ENOENT and
 * ENOTDIR from the path win), then the special last components ("." ".." "/"), then existence, then permissions.
 */
#define LOG_MODULE "vfs"
#include <kernel/core/log.h>
#include "vfs_internal.h"
#include <kernel/memory/mapcache.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/drivers/timer/rtc.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/process/signal.h>
#include <kernel/lib/string.h>
#include <kernel/fs/vfs/page_cache.h>
#include <kernel/fs/vfs/flock.h>
#include <kernel/memory/mm.h>

#define MAX_DRIVERS   8
#define MAX_MOUNTS    16
#define IO_MAX        0x7ffff000u
#define MAX_LINKS     65000u

static vfs_driver_t *drivers[MAX_DRIVERS];
static struct mount mounts[MAX_MOUNTS];
static mutex_t mount_mutex;
static drv_waitq_t sync_wq;                   /* a umount waits here for the syncs in its file system (mount.syncers) */
static uint32_t next_dev = 8;
mutex_t vfs_rename_lock;

uint32_t vfs_time(void) { return wall_seconds(); }

void vfs_init(void) {
    pc_init();
    dcache_init();
}

int vfs_register_driver(vfs_driver_t *drv) {
    if (!drv || !drv->fs_name || !(drv->mount_native || (drv->open && drv->close))) return -EINVAL;
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i] && strcmp(drivers[i]->fs_name, drv->fs_name) == 0) return -EEXIST;
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (!drivers[i]) { drivers[i] = drv; return 0; }
    return -ENOSPC;
}

static vfs_driver_t *find_driver(const char *name) {
    for (int i = 0; i < MAX_DRIVERS; i++)
        if (drivers[i] && strcmp(drivers[i]->fs_name, name) == 0) return drivers[i];
    return NULL;
}

/* ---- mounts ------------------------------------------------------------------ */

/* The look at a mount and the read of its super block are one step under dcache_lock, the lock umount marks a mount dying
 * under: with interrupts on in between, a umount could free the super block first. */
bool vfs_mount_next(unsigned *cursor, const char **path, const char **dev, const char **fs_name, const char **opts) {
    for (; *cursor < MAX_MOUNTS; (*cursor)++) {
        const struct mount *m = &mounts[*cursor];
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
        bool live = m->used && !m->dying;

        if (live) {
            *path = m->path;
            *dev = m->dev;
            *fs_name = m->sb->drv->fs_name;
            *opts = m->opts;
        }
        spinlock_release_irqrestore(&dcache_lock, fl);
        if (!live) continue;
        (*cursor)++;
        return true;
    }
    return false;
}

static void sb_free(struct super_block *sb) {
    if (sb->drv->kill_sb) sb->drv->kill_sb(sb);
    kfree(sb);
}

/* The boot mounts are logged; a program's mounts are not (as on Linux). A loop that mounts and unmounts thousands of times
 * filled the kernel log and the console, and how many lines it wrote depended on timing, so two runs of the same guest
 * printed different text. */
static bool g_mount_log_quiet;

void vfs_mount_log_quiet(void) { g_mount_log_quiet = true; }

int vfs_mount(const char *target, const char *fs_name, const char *device, const char *opts) {
    vfs_driver_t *drv = find_driver(fs_name);
    struct nameidata nd = { 0 };
    struct super_block *sb;
    struct inode *ri;
    struct dentry *rd;
    struct mount *m = NULL;
    bool is_root = !vfs_root.mnt;
    int rc;

    if (!drv) return -ENODEV;
    mutex_lock(&mount_mutex);
    if (!is_root) {
        rc = vfs_walk(NULL, target, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &nd);
        if (rc == 0 && nd.path.dentry == nd.path.mnt->root && nd.path.mnt->parent) { path_put(&nd.path); rc = -EBUSY; }
        if (rc < 0) goto out;
    }
    for (int i = 0; i < MAX_MOUNTS && !m; i++) if (!mounts[i].used) m = &mounts[i];
    if (!m) { rc = -ENOSPC; goto out_path; }
    sb = kmalloc(sizeof(*sb));
    if (!sb) { rc = -ENOMEM; goto out_path; }
    memset(sb, 0, sizeof(*sb));
    sb->drv = drv;
    sb->flags = drv->sb_flags | (drv->mount_native ? 0 : SB_LEGACY);
    sb->dev = next_dev++;
    sb->maxbytes = drv->maxbytes ? drv->maxbytes : 0x7fffffffffffffffull;
    if (drv->mount_native) {
        ri = drv->mount_native(sb, device, opts);
    } else {
        sb->ctx = drv->mount(device, opts);
        ri = sb->ctx ? legacy_root_inode(sb) : NULL;
    }
    if (!ri) {
        LOG_ERROR("mount %s on %s failed", fs_name, target);
        sb_free(sb);
        rc = -EINVAL;
        goto out_path;
    }
    rd = d_alloc(NULL, "", 0);
    if (!rd) { iput(ri); sb_free(sb); rc = -ENOMEM; goto out_path; }
    rd->sb = sb;
    d_instantiate(rd, ri, false);                       /* the one reference the mount holds */
    sb->root = rd;

    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);      /* the slot is free, but sync_get() looks at it under this lock */
    memset(m, 0, sizeof(*m));
    spinlock_release_irqrestore(&dcache_lock, fl);
    m->sb = sb;
    m->root = rd;
    strncpy(m->dev, device ? device : "", sizeof(m->dev) - 1);
    strncpy(m->opts, opts ? opts : "", sizeof(m->opts) - 1);
    if (is_root) {
        strcpy(m->path, "/");
        m->refs = 1;                                    /* vfs_root */
        rd->refs++;
        vfs_root = (struct path){ m, rd };
        m->used = true;
    } else {
        if (d_path(&nd.path, m->path, sizeof(m->path)) < 0) strcpy(m->path, "?");
        m->parent = nd.path.mnt;                        /* the walk's references move to the mount */
        m->mountpoint = nd.path.dentry;
        fl = spinlock_acquire_irqsave(&dcache_lock);
        nd.path.dentry->mounted = m;
        m->used = true;
        spinlock_release_irqrestore(&dcache_lock, fl);
    }
    if (g_mount_log_quiet) LOG_DEBUG("mounted %s on %s", fs_name, m->path);
    else LOG_INFO("mounted %s on %s", fs_name, m->path);
    rc = 0;
    goto out;
out_path:
    path_put(&nd.path);
out:
    mutex_unlock(&mount_mutex);
    return rc;
}

int vfs_umount(const char *target) {
    struct nameidata nd;
    struct mount *m;
    struct super_block *sb;
    int rc;

    mutex_lock(&mount_mutex);
    mc_flush_all();
    mc_close_idle();                                    /* files kept open for the page cache would make the mount busy */
    rc = vfs_walk(NULL, target, LOOKUP_FOLLOW | LOOKUP_DIRECTORY, &nd);
    if (rc < 0) goto out;
    m = nd.path.mnt;
    if (nd.path.dentry != m->root || !m->parent) { path_put(&nd.path); rc = -EINVAL; goto out; }
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
    if (m->refs != 1) rc = -EBUSY;                      /* only the walk's own reference may remain */
    else { m->dying = true; m->mountpoint->mounted = NULL; }
    spinlock_release_irqrestore(&dcache_lock, fl);
    path_put(&nd.path);
    if (rc < 0) goto out;
    fl = spinlock_acquire_irqsave(&dcache_lock);        /* a sync that took the mount before it was marked dying ends first */
    while (m->syncers) {
        spinlock_release(&dcache_lock);
        drv_wait_uninterruptible(&sync_wq);             /* interrupts stay off from the look to the sleep */
        spinlock_acquire(&dcache_lock);
    }
    spinlock_release_irqrestore(&dcache_lock, fl);

    sb = m->sb;
    dcache_purge_sb(sb);
    if (sb->drv->unmount && sb->ctx) rc = sb->drv->unmount(sb->ctx);
    if (rc == 0 && sb->drv->unmount) sb->ctx = NULL;
    if (rc < 0) {                                       /* the file system refused: it stays mounted */
        fl = spinlock_acquire_irqsave(&dcache_lock);
        m->mountpoint->mounted = m;
        m->dying = false;
        spinlock_release_irqrestore(&dcache_lock, fl);
        goto out;
    }
    dput(m->mountpoint);
    mnt_put(m->parent);
    if (sb->drv->kill_sb) sb->drv->kill_sb(sb);         /* drops what the tree pins */
    dput(m->root);
    kfree(sb);
    fl = spinlock_acquire_irqsave(&dcache_lock);        /* the slot is free: sync_get() and vfs_mount_next() look under this lock */
    m->used = false;
    spinlock_release_irqrestore(&dcache_lock, fl);
out:
    mutex_unlock(&mount_mutex);
    return rc;
}

/* sync(2), the flusher thread and shutdown call into every mounted file system. A mount is taken with a count (syncers) in the
 * same step as the look at it (used, not dying), under dcache_lock; umount marks the mount dying under that lock and waits for
 * the count to fall to zero before it frees anything. Without that, a umount ran to its end between the look and the call,
 * with interrupts on: the call read the driver and its context through the freed super block. Neither side holds the mount
 * mutex for it, so a task that mounts and unmounts in a loop cannot keep sync (and the flusher) out, and a sync in progress
 * delays only the umount of the one file system it is in. */
static bool sync_get(struct mount *m) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
    bool live = m->used && !m->dying;

    if (live) m->syncers++;
    spinlock_release_irqrestore(&dcache_lock, fl);
    return live;
}

static void sync_put(struct mount *m) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
    bool wake = --m->syncers == 0 && m->dying;

    spinlock_release_irqrestore(&dcache_lock, fl);
    if (wake) drv_wake_all(&sync_wq);
}

void vfs_sync(void) {
    mc_flush_all();
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct mount *m = &mounts[i];

        if (!sync_get(m)) continue;
        if (m->sb->drv->sync && m->sb->ctx) m->sb->drv->sync(m->sb->ctx);
        sync_put(m);
    }
}

void vfs_shutdown(void) {
    vfs_sync();
    mc_close_idle();                                /* unlinked files the cache kept open are freed before the volume is marked clean */
    for (int i = 0; i < MAX_MOUNTS; i++) {
        struct mount *m = &mounts[i];

        if (!sync_get(m)) continue;
        if (m->sb->drv->shutdown && m->sb->ctx) m->sb->drv->shutdown(m->sb->ctx);
        sync_put(m);
    }
}

/* ---- open files ---------------------------------------------------------------- */

static int path_close(vnode_t *v) { (void)v; return 0; }
static vfs_driver_t path_driver = { .fs_name = "pathfs", .close = path_close };

static int may_create(const struct inode *dir) {
    if (dir->nlink == 0 && S_ISDIR(dir->mode)) return -ENOENT;          /* a removed directory */
    return inode_permission(dir, MAY_WRITE | MAY_EXEC);
}

/* The file of a running program that must not change (ETXTBSY). Linux refuses this for every running program; here it guards
 * init in a test run, see cmdline_key(). */
static struct inode *g_deny_write;

void vfs_deny_write(const char *path) {
    struct nameidata nd;

    if (vfs_walk(NULL, path, LOOKUP_FOLLOW, &nd) == 0) g_deny_write = nd.path.dentry->inode;    /* the reference is kept */
}

static int do_open(struct path *p, int flags, bool created, file_t **out) {
    struct dentry *d = p->dentry;
    struct inode *i = d->inode;
    int acc = flags & O_ACCMODE, rc = 0;
    file_t *f;
    vnode_t *v;

    if (S_ISLNK(i->mode) && !(flags & O_PATH)) return -ELOOP;
    if ((flags & O_DIRECTORY) && !S_ISDIR(i->mode)) return -ENOTDIR;
    if (!(flags & O_PATH)) {
        if (i == g_deny_write && (acc != O_RDONLY || (flags & O_TRUNC))) return -ETXTBSY;
        if (S_ISDIR(i->mode) && (acc != O_RDONLY || (flags & O_TRUNC))) return -EISDIR;
        if (S_ISSOCK(i->mode)) return -ENXIO;
        if (!created) {
            int mask = (acc == O_RDONLY ? MAY_READ : acc == O_WRONLY ? MAY_WRITE : MAY_READ | MAY_WRITE) |
                       ((flags & O_TRUNC) ? MAY_WRITE : 0);
            rc = inode_permission(i, mask);
            if (rc < 0) return rc;
        }
    }
    f = kmalloc(sizeof(*f));
    v = kmalloc(sizeof(*v));
    if (!f || !v) { kfree(f); kfree(v); return -ENOMEM; }
    memset(f, 0, sizeof(*f));
    memset(v, 0, sizeof(*v));
    v->inode = i;
    v->dentry = d;
    if (flags & O_PATH) {
        v->fs_driver = &path_driver;
        v->type = i->mode & S_IFMT;
    } else {
        v->fs_driver = i->sb->drv;
        rc = i->ops->open ? i->ops->open(d, flags, v) : -ENXIO;
        if (rc == 0 && (flags & O_TRUNC) && S_ISREG(v->type) && !created)
            rc = v->fs_driver->truncate ? v->fs_driver->truncate(v, 0) : -EINVAL;
        if (rc == 0 && (flags & O_TRUNC) && S_ISREG(v->type) && !created) mc_truncate(i, 0);
        if (rc < 0 && v->fs_driver->close && v->data) v->fs_driver->close(v);
    }
    if (rc < 0) { kfree(f); kfree(v); return rc; }
    f->vnode = v;
    f->flags = (uint32_t)flags;
    f->path = *p;                                       /* the caller's references move into the file */
    *out = f;
    return 0;
}

/* The directory entry for the last component under a held directory lock: positive, or -ENOENT. */
static int lookup_last(struct nameidata *nd, struct dentry **out) {
    return lookup_child_locked(nd->path.dentry, nd->last, strlen(nd->last), out);
}

static uint32_t current_umask(void) { pcb_t *p = get_current_process(); return p ? p->fs->umask : 0; }

/* A path for the child d of dir (d's reference moves in, the mount gets a new one). */
static struct path path_child(const struct path *dir, struct dentry *d) {
    uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

    dir->mnt->refs++;
    spinlock_release_irqrestore(&dcache_lock, fl);
    return (struct path){ dir->mnt, d };
}

/* The open of a name that may have to be created, with O_EXCL atomic under the directory lock. A symbolic link in the
 * last component is followed by walking its target again as a parent lookup. */
static int open_create(const struct path *start, const char *name, int flags, mode_t mode, file_t **out) {
    struct nameidata nd;
    int rc = vfs_walk(start, name, LOOKUP_PARENT, &nd), links = 0;

    while (rc == 0) {
        struct path dir = nd.path, np;
        struct dentry *d;
        struct inode *di = dir.dentry->inode;
        char *target = NULL;

        if (nd.type != LAST_NORM) { rc = -EISDIR; break; }                  /* "/", ".", ".." */
        mutex_lock(&di->lock);
        rc = lookup_last(&nd, &d);
        if (rc == 0) {
            mutex_unlock(&di->lock);
            np = path_child(&dir, d);
            follow_mount(&np);
            if (flags & O_EXCL) rc = -EEXIST;
            else if (S_ISLNK(np.dentry->inode->mode) && !(flags & O_NOFOLLOW)) {
                if (++links > VFS_SYMLOOP) rc = -ELOOP;
                else if (!np.dentry->inode->ops->readlink) rc = -EINVAL;
                else if (!(target = kmalloc(VFS_PATH_MAX))) rc = -ENOMEM;
                else {
                    rc = np.dentry->inode->ops->readlink(np.dentry, target, VFS_PATH_MAX - 1);
                    if (rc == 0) rc = -ENOENT;
                    if (rc > 0) { target[rc] = '\0'; rc = 0; }
                }
            } else if (S_ISLNK(np.dentry->inode->mode)) rc = -ELOOP;
            else if (d_is_dir(np.dentry)) rc = -EISDIR;
            else if (nd.trailing_slash) rc = -ENOTDIR;
            if (rc == 0 && target) {
                struct nameidata nn;

                rc = vfs_walk(&dir, target, LOOKUP_PARENT, &nn);
                kfree(target);
                path_put(&np);
                path_put(&dir);
                if (rc == 0) nd = nn;
                continue;
            }
            if (rc == 0) rc = do_open(&np, flags, false, out);
            if (rc < 0) path_put(&np);
            path_put(&dir);
            return rc;
        }
        if (rc == -ENOENT) {
            struct dentry *nde;

            if (nd.trailing_slash) rc = -EISDIR;
            else if ((rc = may_create(di)) == 0) {
                nde = d_alloc(dir.dentry, nd.last, strlen(nd.last));
                if (!nde) rc = -ENOMEM;
                else if (!di->ops->create) { dput(nde); rc = -EPERM; }
                else {
                    rc = di->ops->create(di, nde, (mode & 07777 & ~current_umask()) | S_IFREG);
                    if (rc == 0) {
                        mutex_unlock(&di->lock);
                        np = path_child(&dir, nde);
                        rc = do_open(&np, flags, true, out);
                        if (rc < 0) path_put(&np);
                        path_put(&dir);
                        return rc;
                    }
                    dput(nde);
                }
            }
        }
        mutex_unlock(&di->lock);
        break;
    }
    path_put(&nd.path);
    return rc;
}

int vfs_open_at(const struct path *start, const char *name, int flags, mode_t mode, file_t **out) {
    struct nameidata nd;
    unsigned lf = (flags & O_NOFOLLOW) ? 0 : LOOKUP_FOLLOW;
    int rc;

    if (flags & O_CREAT) return open_create(start, name, flags, mode, out);
    if (flags & O_DIRECTORY) lf |= LOOKUP_DIRECTORY;
    rc = vfs_walk(start, name, lf, &nd);
    if (rc < 0) return rc;
    if (S_ISLNK(nd.path.dentry->inode->mode) && !(flags & O_PATH)) rc = -ELOOP;
    else rc = do_open(&nd.path, flags, false, out);
    if (rc < 0) path_put(&nd.path);
    return rc;
}

int vfs_open(const char *path, int flags, mode_t mode, file_t **out) {
    return vfs_open_at(NULL, path, flags, mode, out);
}

int vfs_open_path(const struct path *p, int flags, file_t **out) {
    struct path c = *p;
    int rc;

    path_get(&c);
    rc = do_open(&c, flags, false, out);
    if (rc < 0) path_put(&c);
    return rc;
}

int vfs_close(file_t *f) {
    vnode_t *v = f->vnode;
    struct inode *i = f->path.dentry ? f->path.dentry->inode : NULL, *held = NULL;
    int rc = 0;

    locks_release_file(f);
    if (v->fs_driver->close) rc = v->fs_driver->close(v);
    /* Maybe the last user of a deleted file. Not only when nlink is 0 already: an unlink that runs between a look at nlink
     * and path_put would leave this close holding the last reference with the plain iput, and write-back the last word. */
    if (i && i->ops && i->ops->put_deleted) held = iget(i);
    path_put(&f->path);
    if (held) iput_settled(held);
    kfree(v);
    kfree(f);
    return rc;
}

static bool regular_or_dir(const file_t *f) { return S_ISREG(f->vnode->type) || S_ISDIR(f->vnode->type); }

static uint64_t fsize_limit(void) {
    pcb_t *p = get_current_process();

    return p ? p->tg->rlim[RL_FSIZE].cur : RLIM_INFINITY;
}

ssize_t vfs_pread(file_t *f, void *buf, size_t len, off_t pos) {
    vnode_t *v = f->vnode;

    if ((f->flags & O_PATH) || (f->flags & O_ACCMODE) == O_WRONLY) return -EBADF;
    if (S_ISDIR(v->type)) return -EISDIR;
    if (!v->fs_driver->read) return -EINVAL;
    if (len > IO_MAX) len = IO_MAX;
    mc_before_io(f);
    return v->fs_driver->read(v, pos, buf, len);
}

ssize_t vfs_pwrite(file_t *f, const void *buf, size_t len, off_t pos) {
    vnode_t *v = f->vnode;
    uint64_t lim = fsize_limit();

    if ((f->flags & O_PATH) || (f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (S_ISDIR(v->type)) return -EISDIR;
    if (!v->fs_driver->write) return -EINVAL;
    if (len > IO_MAX) len = IO_MAX;
    if (S_ISREG(v->type)) {
        if ((f->flags & O_APPEND) && v->inode) {        /* as on Linux, pwrite on an O_APPEND descriptor appends */
            struct kstat st;

            if (vfs_fstat(f, &st) == 0) pos = st.st_size;
        }
        if ((uint64_t)pos >= lim) { signal_send_thread(get_current_process(), SIGXFSZ); return -EFBIG; }
        if ((uint64_t)pos + len > lim) len = (size_t)(lim - (uint64_t)pos);
        if (v->inode && (uint64_t)pos + len > v->inode->sb->maxbytes) {
            if ((uint64_t)pos >= v->inode->sb->maxbytes) return -EFBIG;
            len = (size_t)(v->inode->sb->maxbytes - (uint64_t)pos);
        }
    }
    mc_before_io(f);
    ssize_t r = v->fs_driver->write(v, pos, buf, len);
    mc_after_write(f, (uint64_t)pos, r);
    return r;
}

ssize_t vfs_read(file_t *f, void *buf, size_t len) {
    ssize_t n;

    if (!regular_or_dir(f)) return vfs_pread(f, buf, len, 0);
    mutex_lock(&f->pos_lock);
    n = vfs_pread(f, buf, len, f->offset);
    if (n > 0) f->offset += n;
    mutex_unlock(&f->pos_lock);
    return n;
}

ssize_t vfs_write(file_t *f, const void *buf, size_t len) {
    ssize_t n;

    if (!regular_or_dir(f)) return vfs_pwrite(f, buf, len, 0);
    mutex_lock(&f->pos_lock);
    if ((f->flags & O_APPEND) && f->vnode->inode) {
        struct kstat st;

        if (vfs_fstat(f, &st) == 0) f->offset = st.st_size;
    }
    n = vfs_pwrite(f, buf, len, f->offset);
    if (n > 0) f->offset += n;
    mutex_unlock(&f->pos_lock);
    return n;
}

bool vfs_file_is_seekable(const file_t *f) { return regular_or_dir(f); }

off_t vfs_lseek(file_t *f, off_t off, int whence) {
    struct kstat st;
    int64_t base, pos;

    if (f->flags & O_PATH) return -EBADF;
    if (!regular_or_dir(f))                                 /* memory devices accept a seek and ignore it */
        return S_ISCHR(f->vnode->type) && f->vnode->inode && ((f->vnode->inode->rdev >> 8) & 0xfff) == 1 ? 0 : -ESPIPE;
    mutex_lock(&f->pos_lock);
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = f->offset; break;
    case SEEK_END:
    case SEEK_DATA:
    case SEEK_HOLE:
        if (vfs_fstat(f, &st) < 0) { mutex_unlock(&f->pos_lock); return -EIO; }
        base = whence == SEEK_END ? st.st_size : 0;
        if (whence != SEEK_END) {
            if (off < 0 || off > st.st_size || (whence == SEEK_DATA && off >= st.st_size)) {
                mutex_unlock(&f->pos_lock);
                return -ENXIO;
            }
            base = whence == SEEK_DATA ? off : st.st_size;
            off = 0;
        }
        break;
    default: mutex_unlock(&f->pos_lock); return -EINVAL;
    }
    pos = base + off;
    if (pos < 0 || (f->vnode->inode && (uint64_t)pos > f->vnode->inode->sb->maxbytes)) {
        mutex_unlock(&f->pos_lock);
        return -EINVAL;
    }
    f->offset = (off_t)pos;
    mutex_unlock(&f->pos_lock);
    return (off_t)pos;
}

int vfs_getdents64(file_t *f, void *buf, size_t len) {
    vnode_t *v = f->vnode;
    struct vfs_dirent de;
    size_t used = 0;

    if (f->flags & O_PATH) return -EBADF;
    if (!S_ISDIR(v->type) || !v->fs_driver->readdir) return -ENOTDIR;
    mutex_lock(&f->pos_lock);
    for (;;) {
        off_t next = f->offset;
        int rc = v->fs_driver->readdir(v, &next, &de);

        if (rc < 0) { used = used ? used : (size_t)rc; break; }
        if (rc == 0) break;
        size_t nlen = strlen(de.name);
        size_t reclen = (sizeof(struct linux_dirent64) + nlen + 1 + 7) & ~(size_t)7;
        if (used + reclen > len) { if (!used) used = (size_t)-EINVAL; break; }
        struct linux_dirent64 *d = (struct linux_dirent64 *)((char *)buf + used);
        d->d_ino = de.ino;
        d->d_off = next;
        d->d_reclen = (uint16_t)reclen;
        d->d_type = de.type;
        memcpy(d->d_name, de.name, nlen + 1);
        used += reclen;
        f->offset = next;
    }
    mutex_unlock(&f->pos_lock);
    return (int)used;
}

/* A number for a file that has no inode (a pipe end, a socket, an eventfd): unique while it is open, as GNU diff and tar compare them. */
uint64_t vfs_anon_ino(const vnode_t *v) {
    return ((uintptr_t)(v->data ? v->data : (void *)v) >> 4) & 0xffffffffu;
}

int vfs_fstat(file_t *f, struct kstat *st) {
    vnode_t *v = f->vnode;
    struct inode *i = v->inode;

    memset(st, 0, sizeof(*st));
    if (i && !(i->sb->flags & SB_LEGACY)) {
        if (f->path.dentry && i->ops->getattr) return i->ops->getattr(f->path.dentry, st);
        inode_getattr(i, st);
        return 0;
    }
    if (!v->fs_driver->getattr) return -ENOSYS;
    int rc = v->fs_driver->getattr(v, st);
    if (rc == 0 && i) st->st_dev = i->sb->dev;
    if (rc == 0 && !i) {                                 /* anonymous files: one device, a number per file */
        if (!st->st_dev) st->st_dev = 0xe;
        if (!st->st_ino) st->st_ino = vfs_anon_ino(v);
    }
    return rc;
}

int vfs_fstatfs(file_t *f, struct kstatfs *st) {
    vnode_t *v = f->vnode;
    struct super_block *sb = v->inode ? v->inode->sb : NULL;
    int rc = 0;

    memset(st, 0, sizeof(*st));
    st->f_type = v->fs_driver->magic;
    st->f_bsize = st->f_frsize = 4096;
    st->f_namelen = VFS_NAME_MAX;
    if (sb && sb->drv->statfs) rc = sb->drv->statfs(sb->ctx ? sb->ctx : sb, st);
    if (sb) { st->f_type = sb->drv->magic; st->f_fsid[0] = (int32_t)sb->dev; }
    return rc;
}

int vfs_statfs_at(const struct path *start, const char *name, struct kstatfs *st) {
    file_t *f;
    int rc = vfs_open_at(start, name, O_PATH, 0, &f);

    if (rc < 0) return rc;
    rc = vfs_fstatfs(f, st);
    vfs_close(f);
    return rc;
}

int vfs_ftruncate(file_t *f, off_t len) {
    vnode_t *v = f->vnode;
    uint64_t lim = fsize_limit();

    if (f->flags & O_PATH) return -EBADF;
    if (len < 0) return -EINVAL;
    if (!S_ISREG(v->type) || (f->flags & O_ACCMODE) == O_RDONLY) return -EINVAL;
    if ((uint64_t)len > lim) { signal_send_thread(get_current_process(), SIGXFSZ); return -EFBIG; }
    if (v->inode && (uint64_t)len > v->inode->sb->maxbytes) return -EFBIG;
    if (!v->fs_driver->truncate) return -EINVAL;
    mc_before_io(f);
    int rc = v->fs_driver->truncate(v, len);
    if (rc == 0) mc_truncate(v->inode, (uint64_t)len);
    return rc;
}

int vfs_fallocate(file_t *f, int mode, off_t off, off_t len) {
    vnode_t *v = f->vnode;
    uint64_t lim = fsize_limit();

    if (f->flags & O_PATH) return -EBADF;
    if (off < 0 || len <= 0) return -EINVAL;
    if ((f->flags & O_ACCMODE) == O_RDONLY) return -EBADF;
    if (S_ISDIR(v->type)) return -EISDIR;
    if (!S_ISREG(v->type)) return -ENODEV;
    if ((uint64_t)off + (uint64_t)len > lim && !(mode & FALLOC_FL_KEEP_SIZE)) { signal_send_thread(get_current_process(), SIGXFSZ); return -EFBIG; }
    return v->fs_driver->fallocate ? v->fs_driver->fallocate(v, mode, off, len) : -EOPNOTSUPP;
}

int vfs_fsync(file_t *f) {
    vnode_t *v = f->vnode;

    if (f->flags & O_PATH) return -EBADF;
    if (!regular_or_dir(f)) return -EINVAL;
    if (v->fs_driver->fsync) return v->fs_driver->fsync(v);
    return v->inode && v->inode->sb->drv->sync && v->inode->sb->ctx ? v->inode->sb->drv->sync(v->inode->sb->ctx) : 0;
}

uint32_t vfs_poll(file_t *f) {
    vfs_driver_t *d = f->vnode->fs_driver;

    return d->poll ? d->poll(f->vnode) : POLLIN | POLLOUT;
}

int vfs_ioctl(file_t *f, uint32_t cmd, void *arg) {
    vnode_t *v = f->vnode;

    if (f->flags & O_PATH) return -EBADF;
    return v->fs_driver->ioctl ? v->fs_driver->ioctl(v, cmd, arg) : -ENOTTY;
}

/* ---- attributes ------------------------------------------------------------------- */

int vfs_getattr(const struct path *p, struct kstat *st) {
    struct inode *i = p->dentry->inode;

    memset(st, 0, sizeof(*st));
    if (i->ops && i->ops->getattr) return i->ops->getattr(p->dentry, st);
    inode_getattr(i, st);
    return 0;
}

int vfs_setattr(struct dentry *d, const struct iattr *ia) {
    struct inode *i = d->inode;

    if (!i->ops || !i->ops->setattr) return -EPERM;
    if (i->sb->flags & SB_RDONLY) return -EROFS;
    return i->ops->setattr(d, ia);
}

static bool in_group(uint32_t gid) {
    pcb_t *p = get_current_process();

    return p && (p->gid[0] == gid || p->gid[1] == gid || p->gid[2] == gid);
}

/* chmod, chown and utimes with their permission rules, then the file system. */
int vfs_notify_change(struct dentry *d, const struct iattr *in) {
    struct inode *i = d->inode;
    struct iattr ia = *in;
    bool owner = fs_uid() == i->uid, root = fs_is_root();

    if (i->sb->flags & SB_RDONLY) return -EROFS;
    if ((ia.valid & ATTR_MODE) && !owner && !root) return -EPERM;
    if (ia.valid & (ATTR_UID | ATTR_GID)) {
        if (!root) {
            if ((ia.valid & ATTR_UID) && ia.uid != i->uid) return -EPERM;
            if ((ia.valid & ATTR_GID) && ia.gid != i->gid && (!owner || !in_group(ia.gid))) return -EPERM;
        }
        if (!S_ISDIR(i->mode) && !(ia.valid & ATTR_MODE)) {            /* ownership changes drop setuid and setgid */
            uint32_t m = i->mode & 07777;

            m &= ~(uint32_t)S_ISUID;
            if (m & 0010) m &= ~(uint32_t)S_ISGID;
            ia.valid |= ATTR_MODE;
            ia.mode = m;
        }
    }
    if (ia.valid & ATTR_MODE) {
        ia.mode &= 07777;
        if (!root && !in_group(i->gid)) ia.mode &= ~(uint32_t)S_ISGID;
    }
    if (ia.valid & (ATTR_ATIME | ATTR_MTIME)) {
        if (ia.valid & ATTR_TOUCH) {
            if (!owner && !root) { int rc = inode_permission(i, MAY_WRITE); if (rc < 0) return rc; }
        } else if (!owner && !root) {
            return -EPERM;
        }
    }
    return vfs_setattr(d, &ia);
}

int vfs_fsetattr(file_t *f, const struct iattr *ia) {
    if (f->flags & O_PATH) return -EBADF;
    if (!f->path.dentry) return -EPERM;
    return vfs_notify_change(f->path.dentry, ia);
}

int vfs_stat_at(const struct path *start, const char *name, unsigned lookup, struct kstat *st) {
    struct nameidata nd;
    int rc = vfs_walk(start, name, lookup, &nd);

    if (rc < 0) return rc;
    rc = vfs_getattr(&nd.path, st);
    path_put(&nd.path);
    return rc;
}

int vfs_setattr_at(const struct path *start, const char *name, unsigned lookup, const struct iattr *ia) {
    struct nameidata nd;
    int rc = vfs_walk(start, name, lookup, &nd);

    if (rc < 0) return rc;
    rc = vfs_notify_change(nd.path.dentry, ia);
    path_put(&nd.path);
    return rc;
}

int vfs_access_at(const struct path *start, const char *name, int mask, unsigned lookup, bool effective) {
    struct nameidata nd;
    int rc = vfs_walk(start, name, lookup, &nd);

    if (rc < 0) return rc;
    if (mask) {
        const struct inode *i = nd.path.dentry->inode;

        rc = effective ? inode_permission(i, mask) : inode_permission_real(i, mask);
        if (rc == 0 && (mask & MAY_WRITE) && (i->sb->flags & SB_RDONLY)) rc = -EROFS;
    }
    path_put(&nd.path);
    return rc;
}

int vfs_chdir_path(const struct path *p) {
    pcb_t *me = get_current_process();
    struct path old = me->fs->cwd;
    int rc;

    if (!d_is_dir(p->dentry)) return -ENOTDIR;
    rc = inode_permission(p->dentry->inode, MAY_EXEC);
    if (rc < 0) return rc;
    me->fs->cwd = *p;
    path_get(&me->fs->cwd);
    path_put(&old);
    return 0;
}

/* ---- creating names ------------------------------------------------------------------ */

enum create_op { OP_MKDIR, OP_MKNOD, OP_SYMLINK };

static int create_node(const struct path *start, const char *name, enum create_op op, mode_t mode, uint32_t rdev, const char *target) {
    struct nameidata nd;
    struct dentry *d, *nde;
    struct inode *di;
    int rc = vfs_walk(start, name, LOOKUP_PARENT, &nd);

    if (rc < 0) return rc;
    if (nd.type != LAST_NORM) { rc = -EEXIST; goto out; }
    di = nd.path.dentry->inode;
    mutex_lock(&di->lock);
    rc = lookup_last(&nd, &d);
    if (rc == 0) { dput(d); rc = -EEXIST; goto unlock; }
    if (rc != -ENOENT) goto unlock;
    if (op != OP_MKDIR && nd.trailing_slash) { rc = -ENOENT; goto unlock; }
    rc = may_create(di);
    if (rc < 0) goto unlock;
    nde = d_alloc(nd.path.dentry, nd.last, strlen(nd.last));
    if (!nde) { rc = -ENOMEM; goto unlock; }
    switch (op) {
    case OP_MKDIR:   rc = di->ops->mkdir ? di->ops->mkdir(di, nde, (mode & 01777 & ~current_umask()) | S_IFDIR) : -EPERM; break;
    case OP_SYMLINK: rc = di->ops->symlink ? di->ops->symlink(di, nde, target) : -EPERM; break;
    default:
        if (S_ISREG(mode)) rc = di->ops->create ? di->ops->create(di, nde, mode) : -EPERM;
        else rc = di->ops->mknod ? di->ops->mknod(di, nde, mode, rdev) : -EPERM;
        break;
    }
    dput(nde);
unlock:
    mutex_unlock(&di->lock);
out:
    path_put(&nd.path);
    return rc;
}

int vfs_mkdir_at(const struct path *start, const char *name, mode_t mode) {
    return create_node(start, name, OP_MKDIR, mode, 0, NULL);
}

int vfs_mknod_at(const struct path *start, const char *name, mode_t mode, uint32_t rdev) {
    switch (mode & S_IFMT) {
    case 0: mode |= S_IFREG; break;
    case S_IFREG: case S_IFIFO: case S_IFSOCK: break;
    case S_IFCHR: case S_IFBLK: if (!fs_is_root()) return -EPERM; break;
    case S_IFDIR: return -EPERM;
    default: return -EINVAL;
    }
    return create_node(start, name, OP_MKNOD, (mode & S_IFMT) | (mode & 07777 & ~current_umask()), rdev, NULL);
}

int vfs_symlink_at(const char *target, const struct path *start, const char *name) {
    size_t len = strlen(target);

    if (!len) return -ENOENT;
    if (len >= VFS_PATH_MAX) return -ENAMETOOLONG;
    return create_node(start, name, OP_SYMLINK, 0, 0, target);
}

int vfs_link_at(const struct path *ostart, const char *oname, const struct path *nstart, const char *nname, bool follow) {
    struct nameidata on, nn;
    struct dentry *d, *nde;
    struct inode *di, *oi;
    int rc = vfs_walk(ostart, oname, (follow ? LOOKUP_FOLLOW : 0) | (oname[0] ? 0 : LOOKUP_EMPTY), &on);

    if (rc < 0) return rc;
    rc = vfs_walk(nstart, nname, LOOKUP_PARENT, &nn);
    if (rc < 0) { path_put(&on.path); return rc; }
    oi = on.path.dentry->inode;
    di = nn.path.dentry->inode;
    if (nn.type != LAST_NORM) { rc = -EEXIST; goto out; }
    if (on.path.mnt != nn.path.mnt) { rc = -EXDEV; goto out; }
    mutex_lock(&di->lock);
    rc = lookup_last(&nn, &d);
    if (rc == 0) { dput(d); rc = -EEXIST; goto unlock; }
    if (rc != -ENOENT) goto unlock;
    if (nn.trailing_slash) { rc = -ENOENT; goto unlock; }
    rc = may_create(di);
    if (rc < 0) goto unlock;
    if (S_ISDIR(oi->mode) || !di->ops->link) { rc = -EPERM; goto unlock; }
    if (oi->nlink >= MAX_LINKS) { rc = -EMLINK; goto unlock; }
    nde = d_alloc(nn.path.dentry, nn.last, strlen(nn.last));
    if (!nde) { rc = -ENOMEM; goto unlock; }
    rc = di->ops->link(on.path.dentry, di, nde);
    dput(nde);
unlock:
    mutex_unlock(&di->lock);
out:
    path_put(&on.path);
    path_put(&nn.path);
    return rc;
}

/* ---- removing and renaming ------------------------------------------------------------- */

static int check_sticky(const struct inode *dir, const struct inode *victim) {
    if (!(dir->mode & S_ISVTX) || fs_is_root() || fs_uid() == victim->uid || fs_uid() == dir->uid) return 0;
    return -EPERM;
}

int vfs_unlink_at(const struct path *start, const char *name, bool rmdir) {
    struct nameidata nd;
    struct dentry *d;
    struct inode *di, *vi, *held = NULL;
    int rc = vfs_walk(start, name, LOOKUP_PARENT, &nd);

    if (rc < 0) return rc;
    if (nd.type != LAST_NORM) {
        rc = rmdir ? (nd.type == LAST_DOT ? -EINVAL : nd.type == LAST_DOTDOT ? -ENOTEMPTY : -EBUSY)
                   : (nd.type == LAST_ROOT ? -EISDIR : -EISDIR);
        path_put(&nd.path);
        return rc;
    }
    di = nd.path.dentry->inode;
    mutex_lock(&di->lock);
    rc = lookup_last(&nd, &d);
    if (rc < 0) goto unlock;
    vi = d->inode;
    rc = may_create(di);
    if (rc == 0) rc = check_sticky(di, vi);
    if (rc < 0) goto put;
    if (rmdir) {
        if (!S_ISDIR(vi->mode)) { rc = -ENOTDIR; goto put; }
        if (d->mounted || !di->ops->rmdir) { rc = d->mounted ? -EBUSY : -EPERM; goto put; }
        mutex_lock(&vi->lock);
        rc = di->ops->rmdir(di, d);
        mutex_unlock(&vi->lock);
    } else {
        if (S_ISDIR(vi->mode)) { rc = -EISDIR; goto put; }
        if (nd.trailing_slash) { rc = -ENOTDIR; goto put; }
        if (vi->pc || (vi->ops && vi->ops->put_deleted)) held = iget(vi);    /* let go of below, with no lock held */
        rc = di->ops->unlink ? di->ops->unlink(di, d) : -EPERM;
    }
    if (rc == 0) d_delete(d);
put:
    dput(d);
unlock:
    mutex_unlock(&di->lock);
    path_put(&nd.path);
    if (held) {
        if (rc == 0) mc_close_inode(held);               /* the cache's open files would keep the unlinked inode alive */
        iput_settled(held);                              /* the last name and the last user: its space is free on return */
    }
    return rc;
}

static bool is_ancestor(const struct dentry *anc, const struct dentry *d) {
    for (; d; d = d->parent) if (d == anc) return true;
    return false;
}

int vfs_rename_at(const struct path *ostart, const char *oname, const struct path *nstart, const char *nname, unsigned flags) {
    struct nameidata on, nn;
    struct dentry *od, *nd_ = NULL, *neg = NULL;
    struct inode *held = NULL;                      /* a replaced target the page cache has open */
    struct inode *odi, *ndi, *oi;
    bool exchange = flags & RENAME_EXCHANGE, same_dir;
    int rc;

    if (flags & ~(unsigned)(RENAME_NOREPLACE | RENAME_EXCHANGE | RENAME_WHITEOUT)) return -EINVAL;
    if ((flags & RENAME_EXCHANGE) && (flags & (RENAME_NOREPLACE | RENAME_WHITEOUT))) return -EINVAL;
    if (flags & RENAME_WHITEOUT) return -EINVAL;
    rc = vfs_walk(ostart, oname, LOOKUP_PARENT, &on);
    if (rc < 0) return rc;
    rc = vfs_walk(nstart, nname, LOOKUP_PARENT, &nn);
    if (rc < 0) { path_put(&on.path); return rc; }
    odi = on.path.dentry->inode;
    ndi = nn.path.dentry->inode;
    if (on.type != LAST_NORM) { rc = -EBUSY; goto out; }
    if (nn.type != LAST_NORM) { rc = (flags & RENAME_NOREPLACE) ? -EEXIST : -EBUSY; goto out; }
    if (on.path.mnt != nn.path.mnt) { rc = -EXDEV; goto out; }

    mutex_lock(&vfs_rename_lock);
    same_dir = on.path.dentry == nn.path.dentry;
    if (same_dir) mutex_lock(&odi->lock);
    else if (odi < ndi) { mutex_lock(&odi->lock); mutex_lock(&ndi->lock); }
    else { mutex_lock(&ndi->lock); mutex_lock(&odi->lock); }

    rc = lookup_last(&on, &od);
    if (rc < 0) goto unlock;
    oi = od->inode;
    rc = lookup_last(&nn, &nd_);
    if (rc == -ENOENT) { nd_ = NULL; rc = 0; }
    if (rc < 0) goto put_old;
    if (!S_ISDIR(oi->mode) && (on.trailing_slash || (nn.trailing_slash && !exchange))) { rc = -ENOTDIR; goto put_new; }
    if ((flags & RENAME_NOREPLACE) && nd_) { rc = -EEXIST; goto put_new; }
    if (exchange && !nd_) { rc = -ENOENT; goto put_new; }
    if (nd_ && nd_->inode == oi) { rc = 0; goto put_new; }              /* the same file: nothing to do */
    rc = may_create(odi);
    if (rc == 0) rc = may_create(ndi);
    if (rc < 0) goto put_new;
    if (S_ISDIR(oi->mode) && is_ancestor(od, nn.path.dentry)) { rc = -EINVAL; goto put_new; }
    if (nd_ && is_ancestor(nd_, on.path.dentry)) { rc = -ENOTEMPTY; goto put_new; }     /* the target holds the source */
    if (S_ISDIR(oi->mode)) {
        if (!same_dir || exchange) { rc = inode_permission(oi, MAY_WRITE); if (rc < 0) goto put_new; }
    }
    if (exchange && S_ISDIR(nd_->inode->mode) && !same_dir) { rc = inode_permission(nd_->inode, MAY_WRITE); if (rc < 0) goto put_new; }
    rc = check_sticky(odi, oi);
    if (rc == 0 && nd_) rc = check_sticky(ndi, nd_->inode);
    if (rc < 0) goto put_new;
    if (od->mounted || (nd_ && nd_->mounted)) { rc = -EBUSY; goto put_new; }
    if (nd_ && !exchange) {
        bool vd = S_ISDIR(nd_->inode->mode);

        if (S_ISDIR(oi->mode) && !vd) { rc = -ENOTDIR; goto put_new; }
        if (!S_ISDIR(oi->mode) && vd) { rc = -EISDIR; goto put_new; }
    }
    if (!odi->ops->rename) { rc = -EPERM; goto put_new; }
    if (!nd_) {
        neg = d_alloc(nn.path.dentry, nn.last, strlen(nn.last));
        if (!neg) { rc = -ENOMEM; goto put_new; }
    }
    if (nd_ && !exchange && (nd_->inode->pc || (nd_->inode->ops && nd_->inode->ops->put_deleted))) held = iget(nd_->inode);
    rc = odi->ops->rename(odi, od, ndi, nd_ ? nd_ : neg, flags);
    if (rc < 0) goto put_new;
    if (exchange) {
        d_exchange(od, nd_);
    } else {
        if (nd_) d_delete(nd_);
        d_move(od, nn.path.dentry, nn.last);
    }
put_new:
    if (neg) dput(neg);
    if (nd_) dput(nd_);
put_old:
    dput(od);
unlock:
    mutex_unlock(&odi->lock);
    if (!same_dir) mutex_unlock(&ndi->lock);
    mutex_unlock(&vfs_rename_lock);
out:
    path_put(&on.path);
    path_put(&nn.path);
    if (held) {
        if (rc == 0) mc_close_inode(held);           /* the replaced file is unlinked now: the cache must not keep it alive */
        iput_settled(held);
    }
    return rc;
}

int vfs_readlink_at(const struct path *start, const char *name, char *buf, size_t size) {
    struct nameidata nd;
    struct inode *i;
    int rc;

    if (!size) return -EINVAL;
    rc = vfs_walk(start, name, LOOKUP_EMPTY, &nd);
    if (rc < 0) return rc;
    i = nd.path.dentry->inode;
    rc = !S_ISLNK(i->mode) || !i->ops->readlink ? -EINVAL : i->ops->readlink(nd.path.dentry, buf, size);
    path_put(&nd.path);
    return rc;
}
