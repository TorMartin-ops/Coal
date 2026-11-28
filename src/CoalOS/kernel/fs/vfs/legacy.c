/**
 * @file legacy.c
 * @brief Inode operations for the path-based drivers (FAT, devfs, procfs).
 *
 * Those drivers resolve whole paths relative to their mount point. The adapter rebuilds that path from the
 * dentry chain for each operation, so a renamed directory keeps working for everything below it. Attributes come
 * from the driver on every stat, which keeps sizes and times current without a second copy of them.
 */
#include "vfs_internal.h"
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

/* Path of d below its file system's root, in a buffer of VFS_PATH_MAX bytes from the heap. */
static char *rel_path(const struct dentry *d, const char *leaf) {
    char *buf = kmalloc(VFS_PATH_MAX);
    size_t pos = VFS_PATH_MAX, len;
    uintptr_t fl;

    if (!buf) return NULL;
    buf[--pos] = '\0';
    fl = spinlock_acquire_irqsave(&dcache_lock);
    if (leaf) {
        len = strlen(leaf);
        if (len + 2 < pos) { pos -= len; memcpy(buf + pos, leaf, len); buf[--pos] = '/'; }
    }
    for (; d->parent; d = d->parent) {
        len = strlen(d->name);
        if (len + 2 >= pos) break;
        pos -= len;
        memcpy(buf + pos, d->name, len);
        buf[--pos] = '/';
    }
    spinlock_release_irqrestore(&dcache_lock, fl);
    if (pos == VFS_PATH_MAX - 1) buf[--pos] = '/';
    memmove(buf, buf + pos, VFS_PATH_MAX - pos);
    return buf;
}

static struct inode *inode_from_stat(struct super_block *sb, const struct kstat *st, uint32_t type) {
    struct inode *i = inode_alloc(sb, &legacy_inode_ops, st->st_mode ? st->st_mode : type);

    if (!i) return NULL;
    if (st->st_ino) i->ino = st->st_ino;
    i->uid = st->st_uid;
    i->gid = st->st_gid;
    i->nlink = st->st_nlink ? (uint32_t)st->st_nlink : 1;
    i->rdev = (uint32_t)st->st_rdev;
    i->size = st->st_size;
    i->atime = (struct ktime){ st->st_atime, st->st_atime_nsec };
    i->mtime = (struct ktime){ st->st_mtime, st->st_mtime_nsec };
    i->ctime = (struct ktime){ st->st_ctime, st->st_ctime_nsec };
    return i;
}

/* Opens path read-only, asks for the attributes and closes it again. */
static int stat_path(struct super_block *sb, const char *path, struct kstat *st, uint32_t *type) {
    vfs_driver_t *drv = sb->drv;
    vnode_t v;
    int rc;

    memset(&v, 0, sizeof(v));
    v.fs_driver = drv;
    rc = drv->open(sb->ctx, path, O_RDONLY, 0, &v);
    if (rc < 0) return rc;
    memset(st, 0, sizeof(*st));
    if (drv->getattr) rc = drv->getattr(&v, st);
    *type = v.type;
    drv->close(&v);
    return rc;
}

static int instantiate_path(struct dentry *d, const char *path) {
    struct kstat st;
    uint32_t type;
    struct inode *i;
    int rc = stat_path(d->sb, path, &st, &type);

    if (rc < 0) return rc;
    i = inode_from_stat(d->sb, &st, type);
    if (!i) return -ENOMEM;
    d_instantiate(d, i, false);
    return 0;
}

struct inode *legacy_root_inode(struct super_block *sb) {
    struct kstat st;
    uint32_t type;

    if (stat_path(sb, "/", &st, &type) < 0) return NULL;
    return inode_from_stat(sb, &st, type);
}

static int legacy_lookup(struct dentry *dir, const char *name, struct inode **out) {
    char *path = rel_path(dir, name);
    struct kstat st;
    uint32_t type;
    int rc;

    if (!path) return -ENOMEM;
    rc = stat_path(dir->sb, path, &st, &type);
    kfree(path);
    if (rc < 0) return rc;
    *out = inode_from_stat(dir->sb, &st, type);
    return *out ? 0 : -ENOMEM;
}

static int legacy_create(struct inode *dir, struct dentry *d, mode_t mode) {
    struct super_block *sb = dir->sb;
    char *path = rel_path(d->parent, d->name);
    vnode_t v;
    int rc;

    if (!path) return -ENOMEM;
    memset(&v, 0, sizeof(v));
    v.fs_driver = sb->drv;
    rc = sb->drv->open(sb->ctx, path, O_CREAT | O_EXCL | O_RDWR, mode, &v);
    if (rc == 0) {
        sb->drv->close(&v);
        rc = instantiate_path(d, path);
    }
    kfree(path);
    return rc;
}

static int legacy_mkdir(struct inode *dir, struct dentry *d, mode_t mode) {
    struct super_block *sb = dir->sb;
    char *path = rel_path(d->parent, d->name);
    int rc;

    if (!path) return -ENOMEM;
    rc = sb->drv->mkdir ? sb->drv->mkdir(sb->ctx, path, mode) : -EPERM;
    if (rc == 0) rc = instantiate_path(d, path);
    kfree(path);
    return rc;
}

static int legacy_remove(struct inode *dir, struct dentry *d, bool is_dir) {
    struct super_block *sb = dir->sb;
    char *path = rel_path(d, NULL);
    int (*op)(void *, const char *) = is_dir ? sb->drv->rmdir : sb->drv->unlink;
    int rc;

    if (!path) return -ENOMEM;
    rc = op ? op(sb->ctx, path) : -EPERM;
    kfree(path);
    return rc;
}

static int legacy_unlink(struct inode *dir, struct dentry *d) { return legacy_remove(dir, d, false); }
static int legacy_rmdir(struct inode *dir, struct dentry *d) { return legacy_remove(dir, d, true); }

static int legacy_rename(struct inode *odir, struct dentry *od, struct inode *ndir, struct dentry *nd, unsigned flags) {
    struct super_block *sb = odir->sb;
    char *from, *to;
    int rc;

    (void)ndir;
    if (flags & RENAME_EXCHANGE) return -EINVAL;
    if (!sb->drv->rename) return -EPERM;
    from = rel_path(od, NULL);
    to = rel_path(nd->parent, nd->name);
    rc = from && to ? sb->drv->rename(sb->ctx, from, to) : -ENOMEM;
    kfree(from);
    kfree(to);
    return rc;
}

static int legacy_getattr(struct dentry *d, struct kstat *st) {
    char *path = rel_path(d, NULL);
    uint32_t type;
    int rc;

    if (!path) return -ENOMEM;
    rc = stat_path(d->sb, path, st, &type);
    kfree(path);
    if (rc < 0) return rc;
    if (!st->st_mode) st->st_mode = type | 0644;
    st->st_dev = d->sb->dev;
    return 0;
}

static int legacy_setattr(struct dentry *d, const struct iattr *ia) {
    struct super_block *sb = d->sb;
    struct inode *i = d->inode;
    char *path;
    vnode_t v;
    int rc = 0;

    if (((ia->valid & ATTR_UID) && ia->uid != i->uid) || ((ia->valid & ATTR_GID) && ia->gid != i->gid))
        return -EPERM;                                  /* these file systems store no owner */
    if (!(ia->valid & (ATTR_MODE | ATTR_ATIME | ATTR_MTIME))) return 0;
    path = rel_path(d, NULL);
    if (!path) return -ENOMEM;
    memset(&v, 0, sizeof(v));
    v.fs_driver = sb->drv;
    rc = sb->drv->open(sb->ctx, path, O_RDONLY, 0, &v);
    kfree(path);
    if (rc < 0) return rc;
    if (ia->valid & ATTR_MODE) rc = sb->drv->chmod ? sb->drv->chmod(&v, ia->mode) : -EPERM;
    if (rc == 0 && (ia->valid & (ATTR_ATIME | ATTR_MTIME))) {
        struct kstat st;
        int64_t at = ia->atime.sec, mt = ia->mtime.sec;

        if (!sb->drv->utime) rc = -EPERM;
        else {
            memset(&st, 0, sizeof(st));
            if (sb->drv->getattr && sb->drv->getattr(&v, &st) == 0) {
                if (!(ia->valid & ATTR_ATIME)) at = st.st_atime;
                if (!(ia->valid & ATTR_MTIME)) mt = st.st_mtime;
            }
            rc = sb->drv->utime(&v, (uint32_t)at, (uint32_t)mt);
        }
    }
    sb->drv->close(&v);
    return rc;
}

static int legacy_open(struct dentry *d, int flags, vnode_t *v) {
    struct super_block *sb = d->sb;
    char *path = rel_path(d, NULL);
    int rc;

    if (!path) return -ENOMEM;
    rc = sb->drv->open(sb->ctx, path, flags & ~(O_CREAT | O_EXCL | O_TRUNC), 0, v);
    kfree(path);
    return rc;
}

const struct inode_ops legacy_inode_ops = {
    .lookup = legacy_lookup,
    .create = legacy_create,
    .mkdir = legacy_mkdir,
    .unlink = legacy_unlink,
    .rmdir = legacy_rmdir,
    .rename = legacy_rename,
    .getattr = legacy_getattr,
    .setattr = legacy_setattr,
    .open = legacy_open,
};
