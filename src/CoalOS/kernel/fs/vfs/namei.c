/**
 * @file namei.c
 * @brief Path walk: components, "." and "..", mount points, symbolic links, trailing slashes; permissions.
 *
 * vfs_walk() resolves a path iteratively. A symbolic link pushes its text on a small stack, so following
 * VFS_SYMLOOP links needs no recursion and the kernel stack stays shallow. Errors follow Linux: ENOTDIR when a
 * non-directory is used as one, ENOENT for a missing component or an empty path, ELOOP past 40 links,
 * ENAMETOOLONG for a component over 255 bytes.
 */
#include "vfs_internal.h"
#include <kernel/process/process.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

struct path vfs_root;

uint32_t fs_uid(void) { pcb_t *p = get_current_process(); return p ? p->uid[1] : 0; }
uint32_t fs_gid(void) { pcb_t *p = get_current_process(); return p ? p->gid[1] : 0; }

int inode_permission_as(const struct inode *i, int mask, uint32_t uid, uint32_t gid, uint64_t caps) {
    uint32_t mode = i->mode;

    if (i->sb->flags & SB_PERMISSIVE) return 0;
    if ((mask & MAY_WRITE) && (i->sb->flags & SB_RDONLY) && (S_ISREG(mode) || S_ISDIR(mode) || S_ISLNK(mode))) return -EROFS;
    const pcb_t *p = get_current_process();
    uint32_t bits = uid == i->uid ? mode >> 6 : gid == i->gid || (p && cred_has_group(p, i->gid)) ? mode >> 3 : mode;
    if (!(mask & ~(int)bits & 7)) return 0;
    if ((caps & CAP_BIT(CAP_DAC_READ_SEARCH)) && (S_ISDIR(mode) ? !(mask & MAY_WRITE) : !(mask & (MAY_WRITE | MAY_EXEC)))) return 0;
    if ((caps & CAP_BIT(CAP_DAC_OVERRIDE)) && (S_ISDIR(mode) || !(mask & MAY_EXEC) || (mode & 0111))) return 0;     /* not a file without any x bit */
    return -EACCES;
}

uint64_t fs_caps(void) { pcb_t *p = get_current_process(); return p ? p->caps.effective : CAP_ALL; }

int inode_permission(const struct inode *i, int mask) { return inode_permission_as(i, mask, fs_uid(), fs_gid(), fs_caps()); }

int inode_permission_real(const struct inode *i, int mask) {
    pcb_t *p = get_current_process();

    /* access(2) asks for the real user: root has what it is permitted, anyone else nothing */
    return inode_permission_as(i, mask, p ? p->uid[0] : 0, p ? p->gid[0] : 0, !p ? CAP_ALL : p->uid[0] ? 0 : p->caps.permitted);
}

/* ---- mounts ------------------------------------------------------------------ */

/* Replaces the references of p by references on (m, d), which the caller took. */
static void path_swap(struct path *p, struct mount *m, struct dentry *d) {
    struct path old = *p;

    p->mnt = m;
    p->dentry = d;
    path_put(&old);
}

void follow_mount(struct path *p) {
    for (;;) {
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);
        struct mount *m = p->dentry->mounted;

        if (!m) { spinlock_release_irqrestore(&dcache_lock, fl); return; }
        m->refs++;
        m->root->refs++;
        spinlock_release_irqrestore(&dcache_lock, fl);
        path_swap(p, m, m->root);
    }
}

/* Leaves the root of a mounted file system for the directory it covers. */
void follow_up(struct path *p) {
    while (p->dentry == p->mnt->root && p->mnt->parent) {
        struct mount *m = p->mnt->parent;
        struct dentry *d = p->mnt->mountpoint;
        uintptr_t fl = spinlock_acquire_irqsave(&dcache_lock);

        m->refs++;
        d->refs++;
        spinlock_release_irqrestore(&dcache_lock, fl);
        path_swap(p, m, d);
    }
}

/* ---- lookup of one name ----------------------------------------------------------- */

int lookup_child_locked(struct dentry *dir, const char *name, size_t len, struct dentry **out) {
    struct dentry *d = d_lookup(dir, name, len);
    struct inode *i;
    char buf[VFS_NAME_MAX + 1];
    int rc;

    if (d) { *out = d; return 0; }
    if (!dir->inode->ops->lookup) return -ENOENT;
    memcpy(buf, name, len);
    buf[len] = '\0';
    rc = dir->inode->ops->lookup(dir, buf, &i);
    if (rc < 0) return rc;
    d = d_alloc(dir, name, len);
    if (!d) { iput(i); return -ENOMEM; }
    d_instantiate(d, i, dir->sb->flags & SB_PINNED);
    *out = d;
    return 0;
}

int vfs_lookup_child(struct path *dir, const char *name, size_t len, struct dentry **out) {
    struct dentry *d = d_lookup(dir->dentry, name, len);
    int rc;

    if (d) { *out = d; return 0; }
    if (!dir->dentry->inode->ops->lookup) return -ENOENT;
    mutex_lock(&dir->dentry->inode->lock);
    rc = lookup_child_locked(dir->dentry, name, len, out);
    mutex_unlock(&dir->dentry->inode->lock);
    return rc;
}

/* ---- the walk ------------------------------------------------------------------------ */

/* One level of the stack: buf is the link text being walked, p the rest of the path that contained the link. */
struct frame { char *buf; const char *p; };

static bool rest_empty(const struct frame *st, int depth, const char *p) {
    for (;;) {
        while (*p == '/') p++;
        if (*p) return false;
        if (depth == 0) return true;
        p = st[--depth].p;
    }
}

/* Whether a slash follows the current component, here or in the paths that held the links being followed. */
static bool rest_has_slash(const struct frame *st, int depth, const char *p) {
    for (;;) {
        if (*p == '/') return true;
        if (*p || depth == 0) return false;
        p = st[--depth].p;
    }
}

static void drop_frames(struct frame *st, int depth) {
    while (depth > 0) kfree(st[depth--].buf);
}

static int read_link(struct dentry *d, char **out) {
    char *buf = kmalloc(VFS_PATH_MAX);
    int n;

    if (!buf) return -ENOMEM;
    n = d->inode->ops && d->inode->ops->readlink ? d->inode->ops->readlink(d, buf, VFS_PATH_MAX - 1) : -EINVAL;
    if (n < 0) { kfree(buf); return n; }
    if (n == 0) { kfree(buf); return -ENOENT; }
    buf[n] = '\0';
    *out = buf;
    return 0;
}

int vfs_walk(const struct path *start, const char *name, unsigned flags, struct nameidata *nd) {
    struct frame st[VFS_SYMLOOP + 1];
    struct path cur;
    const char *p = name;
    int depth = 0, err;

    nd->flags = flags;
    nd->links = 0;
    nd->type = LAST_NORM;
    nd->trailing_slash = false;
    nd->last[0] = '\0';
    nd->path = (struct path){ NULL, NULL };
    if (*name != '/' && !start) start = get_current_process() ? &get_current_process()->fs->cwd : &vfs_root;
    if (!*name) {
        if (!(flags & LOOKUP_EMPTY)) return -ENOENT;
        cur = *start;
        path_get(&cur);
        nd->path = cur;
        return 0;
    }
    cur = *name == '/' ? vfs_root : *start;
    path_get(&cur);
    st[0].buf = NULL;

    for (;;) {
        while (*p == '/') p++;
        if (!*p) {                                      /* a link target that ended: back to the path that held it */
            if (depth > 0) { kfree(st[depth].buf); p = st[--depth].p; continue; }
            nd->type = LAST_ROOT;                       /* only a path of slashes gets here */
            break;
        }
        const char *comp = p;
        while (*p && *p != '/') p++;
        struct dentry *far = *p ? d_walk_cached(cur.dentry, &comp) : NULL;
        if (far) {                                      /* past directories of the same mount: only the dentry changes */
            dput(cur.dentry);
            cur.dentry = far;
            for (p = comp; *p && *p != '/'; ) p++;
        }
        size_t len = (size_t)(p - comp);
        if (len > VFS_NAME_MAX) { err = -ENAMETOOLONG; goto fail; }
        bool last = rest_empty(st, depth, p);
        bool tslash = last && rest_has_slash(st, depth, p);
        enum last_type type = len == 1 && comp[0] == '.' ? LAST_DOT : len == 2 && comp[0] == '.' && comp[1] == '.' ? LAST_DOTDOT : LAST_NORM;

        if (last && (flags & LOOKUP_PARENT)) {
            if (!d_is_dir(cur.dentry)) { err = -ENOTDIR; goto fail; }
            memcpy(nd->last, comp, len);
            nd->last[len] = '\0';
            nd->type = type;
            nd->trailing_slash = tslash;
            break;
        }
        if (!d_is_dir(cur.dentry)) { err = -ENOTDIR; goto fail; }
        err = inode_permission(cur.dentry->inode, MAY_EXEC);
        if (err) goto fail;

        if (type == LAST_DOTDOT) {
            follow_up(&cur);
            if (cur.dentry->parent) {
                struct dentry *par = dget(cur.dentry->parent);

                dput(cur.dentry);
                cur.dentry = par;
            }
        } else if (type == LAST_NORM) {
            struct path dir = cur;
            struct dentry *d;
            uintptr_t fl;

            err = vfs_lookup_child(&dir, comp, len, &d);
            if (err) goto fail;
            fl = spinlock_acquire_irqsave(&dcache_lock);
            cur.mnt->refs++;                            /* dir keeps the old references, cur gets new ones */
            spinlock_release_irqrestore(&dcache_lock, fl);
            cur.dentry = d;
            follow_mount(&cur);
            if (S_ISLNK(cur.dentry->inode->mode) && (!last || (flags & LOOKUP_FOLLOW) || tslash)) {
                char *target;

                if (++nd->links > VFS_SYMLOOP) { path_put(&dir); err = -ELOOP; goto fail; }
                err = read_link(cur.dentry, &target);
                if (err) { path_put(&dir); goto fail; }
                path_put(&cur);
                cur = dir;                              /* a link is resolved from the directory that held it */
                if (*target == '/') {
                    path_put(&cur);
                    cur = vfs_root;
                    path_get(&cur);
                }
                st[depth].p = p;
                st[++depth].buf = target;
                p = target;
                continue;
            }
            path_put(&dir);
        }
        if (last) {
            nd->type = type;
            nd->trailing_slash = tslash;
            break;
        }
    }
    if (((flags & LOOKUP_DIRECTORY) || nd->trailing_slash) && !d_is_dir(cur.dentry)) { err = -ENOTDIR; goto fail; }
    drop_frames(st, depth);
    nd->path = cur;
    return 0;

fail:
    drop_frames(st, depth);
    path_put(&cur);
    return err;
}
