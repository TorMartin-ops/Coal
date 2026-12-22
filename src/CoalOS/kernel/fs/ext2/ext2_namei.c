/**
 * @file ext2_namei.c
 * @brief ext2 inode operations: creating, linking, removing and renaming names, attributes, symbolic links, open.
 *
 * The VFS holds the parent directory's mutex (and the victim's, for rmdir; both parents and the global rename lock
 * for a rename). A new file is built in the order inode, directory entry; a removed name goes in the reverse order:
 * entry first, then the link count, so a crash in between leaves a block or an inode too many rather than a name
 * for something that is gone.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/pipe.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

static int writable(const struct inode *dir) {
    const struct ext2_sb_info *sbi = EI(dir)->sbi;

    return sbi->rdonly || sbi->shut ? -EROFS : 0;
}

static void dir_changed(struct inode *dir) {
    ext2_touch(dir, true);
    ext2_write_inode(dir);
}

static int ext2_lookup(struct dentry *dir, const char *name, struct inode **out) {
    struct ext2_sb_info *sbi = EI(dir->inode)->sbi;
    uint32_t ino;
    int rc = ext2_dir_lookup(dir->inode, name, strlen(name), &ino);

    return rc ? rc : ext2_iget(sbi, ino, out);
}

/* Gives a freshly built inode its name in dir. On failure the inode is dropped (and with it its blocks). */
static int link_new(struct inode *dir, struct dentry *d, struct inode *i) {
    int rc = ext2_write_inode(i);

    if (rc == 0) rc = ext2_dir_add(dir, d->name, strlen(d->name), (uint32_t)i->ino, i->mode);
    if (rc) {
        ext2_nlink_set(i, 0);
        iput(i);
        return rc;
    }
    dir_changed(dir);
    d_instantiate(d, i, false);
    return 0;
}

static int ext2_create(struct inode *dir, struct dentry *d, mode_t mode) {
    int rc = writable(dir);
    struct inode *i;

    if (rc) return rc;
    i = ext2_new_inode(dir, mode, 0, &rc);
    return i ? link_new(dir, d, i) : rc;
}

static int ext2_mknod(struct inode *dir, struct dentry *d, mode_t mode, uint32_t rdev) {
    int rc = writable(dir);
    struct inode *i;

    if (rc) return rc;
    i = ext2_new_inode(dir, mode, rdev, &rc);
    return i ? link_new(dir, d, i) : rc;
}

static int ext2_mkdir(struct inode *dir, struct dentry *d, mode_t mode) {
    int rc = writable(dir);
    struct inode *i;

    if (rc) return rc;
    if (dir->nlink >= EXT2_LINK_MAX) return -EMLINK;
    i = ext2_new_inode(dir, mode, 0, &rc);
    if (!i) return rc;
    ext2_nlink_set(i, 2);
    rc = ext2_dir_init(i, (uint32_t)dir->ino);
    if (rc == 0) rc = link_new(dir, d, i);
    else { ext2_nlink_set(i, 0); iput(i); }
    if (rc == 0) { ext2_nlink_add(dir, 1); ext2_write_inode(dir); }
    return rc;
}

static int ext2_symlink(struct inode *dir, struct dentry *d, const char *target) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    size_t len = strlen(target);
    int rc = writable(dir);
    struct inode *i;

    if (rc) return rc;
    i = ext2_new_inode(dir, S_IFLNK | 0777, 0, &rc);
    if (!i) return rc;
    if (len < EXT2_FAST_SYMLINK) {
        memcpy(EI(i)->blk, target, len);
    } else {                                                /* a slow link keeps its text in blocks of its own */
        for (size_t off = 0; off <= len && rc == 0; off += sbi->bs) {
            uint32_t pb;
            struct ebuf *b;

            rc = ext2_bmap(i, (uint32_t)(off / sbi->bs), true, &pb);
            if (rc) break;
            b = eb_new(sbi, pb);
            if (!b) { rc = -EIO; break; }
            memcpy(b->data, target + off, MIN(sbi->bs, len + 1 - off));     /* with the NUL, as Linux stores it */
            rc = eb_write_now(sbi, b);                      /* the text is on the disk before the inode that points at it */
            eb_put(sbi, b);
        }
    }
    i->size = (int64_t)len;
    if (rc) { ext2_nlink_set(i, 0); iput(i); return rc; }
    return link_new(dir, d, i);
}

static int ext2_link(struct dentry *old, struct inode *dir, struct dentry *d) {
    struct inode *i = old->inode;
    int rc = writable(dir);

    if (rc) return rc;
    if (i->nlink == 0) return -ENOENT;
    if (i->nlink >= EXT2_LINK_MAX) return -EMLINK;
    ext2_nlink_add(i, 1);
    ext2_touch(i, false);
    ext2_write_inode(i);
    rc = ext2_dir_add(dir, d->name, strlen(d->name), (uint32_t)i->ino, i->mode);
    if (rc) {
        ext2_nlink_add(i, -1);
        ext2_write_inode(i);
        return rc;
    }
    dir_changed(dir);
    d_instantiate(d, iget(i), false);
    return 0;
}

/* The name is gone from its directory: drop a link, and put the inode on the orphan list when that was the last. */
static void drop_link(struct inode *i, bool whole) {
    if (whole) ext2_nlink_set(i, 0); else ext2_nlink_add(i, -1);
    ext2_touch(i, false);
    if (i->nlink == 0) ext2_orphan_add(i);
    ext2_write_inode(i);
}

static int ext2_unlink(struct inode *dir, struct dentry *d) {
    int rc = writable(dir);

    if (rc) return rc;
    rc = ext2_dir_remove(dir, d->name, strlen(d->name), false);
    if (rc) return rc;
    drop_link(d->inode, false);
    dir_changed(dir);
    return 0;
}

static int ext2_rmdir(struct inode *dir, struct dentry *d) {
    int rc = writable(dir);

    if (rc) return rc;
    rc = ext2_dir_empty(d->inode);
    if (rc) return rc;
    rc = ext2_dir_remove(dir, d->name, strlen(d->name), false);
    if (rc) return rc;
    drop_link(d->inode, true);
    ext2_nlink_add(dir, -1);
    dir_changed(dir);
    return 0;
}

static int ext2_rename(struct inode *odir, struct dentry *od, struct inode *ndir, struct dentry *nd, unsigned flags) {
    struct inode *oi = od->inode, *ni = nd->inode;          /* ni: the victim, or NULL for a free name */
    bool moved_dir = S_ISDIR(oi->mode), cross = odir != ndir;
    bool lock_oi = moved_dir && cross, lock_ni = ni && S_ISDIR(ni->mode);
    bool gate = ni != NULL;                                 /* a flush sees all of a replacement or nothing (eb_hold) */
    int rc = writable(odir);
    uint32_t ob = 0, nb = 0;                                /* directory blocks of the old and the new entry */
    struct ebuf_hold *hold = NULL;

    if (rc) return rc;
    if (flags & ~(unsigned)RENAME_NOREPLACE) return -EINVAL;
    if (rc == 0 && EI(odir)->sbi->bc_strong) rc = ext2_settle(EI(odir)->sbi);        /* an earlier rename is settled first: two of them can ask for opposite orders */
    if (rc) return rc;
    if (gate) eb_writers_enter(EI(odir)->sbi);
    if (lock_oi) mutex_lock(&oi->lock);                     /* ".." of the moved directory changes */
    if (lock_ni) mutex_lock(&ni->lock);                     /* it must stay empty meanwhile */
    if (ni && S_ISDIR(ni->mode)) rc = ext2_dir_empty(ni);
    if (rc == 0 && moved_dir && cross && !ni && ndir->nlink >= EXT2_LINK_MAX) rc = -EMLINK;
    /* What keeps the order on the disk is asked for before anything changes: without the memory for it the rename fails. */
    if (rc == 0) rc = ext2_dir_blk(odir, od->name, strlen(od->name), &ob);
    if (rc == 0) rc = eb_order_room(EI(odir)->sbi, ob, 2);
    if (rc == 0 && ni) {
        rc = ext2_dir_blk(ndir, nd->name, strlen(nd->name), &nb);
        if (rc == 0) rc = eb_order_room(EI(odir)->sbi, nb, 2);
        if (rc == 0) rc = ext2_hold_inode(ni, nb, &hold);
    }
    if (rc == 0) {
        if (ni) rc = ext2_dir_retarget(ndir, nd->name, strlen(nd->name), (uint32_t)oi->ino, oi->mode);
        else {
            rc = ext2_dir_add(ndir, nd->name, strlen(nd->name), (uint32_t)oi->ino, oi->mode);
            if (rc == 0) rc = ext2_dir_blk(ndir, nd->name, strlen(nd->name), &nb);
        }
        if (rc && hold) eb_hold_cancel(EI(odir)->sbi, hold);
    }
    if (rc == 0) rc = ext2_dir_remove(odir, od->name, strlen(od->name), true);
    if (rc == 0) eb_order_strong(EI(odir)->sbi, ob, nb);                       /* the new name before the old one goes */
    if (rc == 0 && lock_oi) rc = ext2_dir_set_parent(oi, (uint32_t)ndir->ino);
    if (rc == 0) {
        if (cross && moved_dir) { ext2_nlink_add(odir, -1); ext2_nlink_add(ndir, 1); }
        if (ni) {
            if (S_ISDIR(ni->mode)) ext2_nlink_add(ndir, -1);
            drop_link(ni, S_ISDIR(ni->mode));
        }
        ext2_touch(oi, false);
        ext2_write_inode(oi);
        dir_changed(odir);
        if (cross) dir_changed(ndir);
    }
    if (lock_ni) mutex_unlock(&ni->lock);
    if (lock_oi) mutex_unlock(&oi->lock);
    if (gate) eb_writers_leave(EI(odir)->sbi);
    return rc;
}

static int ext2_readlink(struct dentry *d, char *buf, size_t size) { return ext2_symlink_read(d->inode, buf, size); }

static int ext2_getattr(struct dentry *d, struct kstat *st) {
    struct inode *i = d->inode;

    inode_getattr(i, st);
    st->st_blocks = EI(i)->i_blocks;
    st->st_blksize = EI(i)->sbi->bs;
    return 0;
}

static int ext2_setattr(struct dentry *d, const struct iattr *ia) {
    struct inode *i = d->inode;
    struct ext2_inode_info *ei = EI(i);
    struct ktime now;
    uintptr_t fl;
    int rc = writable(i);

    if (rc) return rc;
    ktime_now(&now);
    fl = spinlock_acquire_irqsave(&ei->flock);
    if (ia->valid & ATTR_MODE) i->mode = (i->mode & S_IFMT) | (ia->mode & 07777);
    if (ia->valid & ATTR_UID) i->uid = ia->uid;
    if (ia->valid & ATTR_GID) i->gid = ia->gid;
    if (ia->valid & ATTR_ATIME) i->atime = ia->atime;
    if (ia->valid & ATTR_MTIME) i->mtime = ia->mtime;
    i->ctime = now;
    spinlock_release_irqrestore(&ei->flock, fl);
    return ext2_write_inode(i);
}

static int ext2_open(struct dentry *d, int flags, vnode_t *v) {
    struct inode *i = d->inode;

    switch (i->mode & S_IFMT) {
    case S_IFREG: case S_IFDIR: v->type = i->mode & S_IFMT; return 0;
    case S_IFCHR: return devfs_open_rdev(i->rdev, v);
    case S_IFIFO: return pipe_fifo_open(i, flags, v);
    case S_IFLNK: return -ELOOP;
    default:      return -ENXIO;
    }
}

const struct inode_ops ext2_iops = {
    .lookup = ext2_lookup, .create = ext2_create, .mkdir = ext2_mkdir, .mknod = ext2_mknod, .symlink = ext2_symlink,
    .link = ext2_link, .unlink = ext2_unlink, .rmdir = ext2_rmdir, .rename = ext2_rename, .readlink = ext2_readlink,
    .getattr = ext2_getattr, .setattr = ext2_setattr, .open = ext2_open, .evict = ext2_evict, .put_deleted = ext2_put_deleted, .xattr_commit = ext2_xattr_commit,
};
