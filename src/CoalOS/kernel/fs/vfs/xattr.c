/**
 * @file xattr.c
 * @brief Extended attributes kept in the inode, for file systems that set SB_XATTR (tmpfs).
 *
 * Namespaces: user.* on regular files and directories, trusted.* (CAP_SYS_ADMIN only) and security.* (anybody reads,
 * CAP_SYS_ADMIN writes, CAP_SETFCAP for security.capability). system.* (ACLs) is not supported. The list is short and searched
 * linearly; the inode lock guards it.
 */
#include <kernel/fs/vfs/vfs.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/process/cred.h>

#define XATTR_NAME_MAX 255
#define XATTR_SIZE_MAX 65536
#define XATTR_LIST_MAX 65536

struct xattr {
    struct xattr *next;
    char *name;
    void *val;
    size_t len;
};

enum ns { NS_USER, NS_TRUSTED, NS_SECURITY };

/* The namespace of name, or -EOPNOTSUPP (unknown prefix, system.*) or -ERANGE (name too long or empty after the prefix). */
static int ns_of(const char *name) {
    size_t n = strlen(name);
    int ns;

    if (n > XATTR_NAME_MAX) return -ERANGE;
    if (!strncmp(name, "user.", 5)) { ns = NS_USER; n -= 5; }
    else if (!strncmp(name, "trusted.", 8)) { ns = NS_TRUSTED; n -= 8; }
    else if (!strncmp(name, "security.", 9)) { ns = NS_SECURITY; n -= 9; }
    else return -EOPNOTSUPP;
    return n ? ns : -EINVAL;
}

/* Access to the attribute: user.* follows the file's permissions and only exists on files and directories. */
static int allowed(struct inode *i, const char *name, int ns, bool write) {
    if (!(i->sb->flags & SB_XATTR)) return -EOPNOTSUPP;
    if (ns == NS_TRUSTED && !capable(CAP_SYS_ADMIN)) return write ? -EPERM : -ENODATA;
    if (ns == NS_SECURITY && write && !capable(strcmp(name, "security.capability") ? CAP_SYS_ADMIN : CAP_SETFCAP)) return -EPERM;
    if (ns == NS_USER) {
        if (!S_ISREG(i->mode) && !S_ISDIR(i->mode)) return write ? -EPERM : -ENODATA;
        return inode_permission(i, write ? MAY_WRITE : MAY_READ);
    }
    return 0;
}

static struct xattr *find(struct inode *i, const char *name) {
    for (struct xattr *x = i->xattrs; x; x = x->next)
        if (!strcmp(x->name, name)) return x;
    return NULL;
}

long vfs_getxattr(struct inode *i, const char *name, void *buf, size_t size) {
    int ns = ns_of(name);
    long rc;

    if (ns < 0) return ns;
    if ((rc = allowed(i, name, ns, false)) != 0) return rc;
    mutex_lock(&i->lock);
    struct xattr *x = find(i, name);
    if (!x) rc = -ENODATA;
    else if (!size) rc = (long)x->len;
    else if (size < x->len) rc = -ERANGE;
    else { memcpy(buf, x->val, x->len); rc = (long)x->len; }
    mutex_unlock(&i->lock);
    return rc;
}

long vfs_setxattr(struct inode *i, const char *name, const void *val, size_t len, int flags) {
    int ns = ns_of(name);
    long rc;

    if (flags & ~(XATTR_CREATE | XATTR_REPLACE) || flags == (XATTR_CREATE | XATTR_REPLACE)) return -EINVAL;
    if (ns < 0) return ns;
    if (len > XATTR_SIZE_MAX) return -E2BIG;
    if ((rc = allowed(i, name, ns, true)) != 0) return rc;
    if (i->sb->flags & SB_RDONLY) return -EROFS;
    char *nm = kmalloc(strlen(name) + 1);
    void *v = kmalloc(len ? len : 1);
    if (!nm || !v) { kfree(nm); kfree(v); return -ENOMEM; }
    strcpy(nm, name);
    memcpy(v, val, len);
    mutex_lock(&i->lock);
    struct xattr *x = find(i, name);
    if (x && (flags & XATTR_CREATE)) rc = -EEXIST;
    else if (!x && (flags & XATTR_REPLACE)) rc = -ENODATA;
    else rc = 0;
    if (rc == 0) {
        void *old = NULL;
        size_t oldlen = 0;
        bool added = false;

        if (x) {
            old = x->val;
            oldlen = x->len;
            x->val = v;
            x->len = len;
            v = NULL;
        } else if ((x = kmalloc(sizeof(*x)))) {
            x->name = nm; x->val = v; x->len = len;
            x->next = i->xattrs;
            i->xattrs = x;
            nm = v = NULL;
            added = true;
        } else {
            rc = -ENOMEM;
        }
        if (rc == 0) {
            inode_touch(i, false);
            if (i->ops && i->ops->xattr_commit) rc = i->ops->xattr_commit(i);
            if (rc != 0 && added) {                         /* not stored: back to the list as it was */
                i->xattrs = x->next;
                v = x->val;
                nm = x->name;
                kfree(x);
            } else if (rc != 0) {
                v = x->val;
                x->val = old;
                x->len = oldlen;
            } else {
                kfree(old);
            }
        }
    }
    mutex_unlock(&i->lock);
    kfree(nm);
    kfree(v);
    return rc;
}

long vfs_listxattr(struct inode *i, char *buf, size_t size) {
    size_t total = 0;

    if (!(i->sb->flags & SB_XATTR)) return size ? -EOPNOTSUPP : 0;      /* a file system without them has an empty list, as Linux's generic one */
    mutex_lock(&i->lock);
    /* newest first in the chain; list in creation order */
    size_t n = 0;
    for (struct xattr *x = i->xattrs; x; x = x->next) n++;
    for (size_t k = n; k-- > 0;) {
        struct xattr *x = i->xattrs;
        for (size_t j = 0; j < k; j++) x = x->next;
        int ns = ns_of(x->name);
        if (ns == NS_TRUSTED && !capable(CAP_SYS_ADMIN)) continue;
        size_t l = strlen(x->name) + 1;
        if (size && total + l <= size) memcpy(buf + total, x->name, l);
        total += l;
    }
    mutex_unlock(&i->lock);
    if (size && total > size) return -ERANGE;
    return (long)total;
}

long vfs_removexattr(struct inode *i, const char *name) {
    int ns = ns_of(name);
    long rc;

    if (ns < 0) return ns;
    if ((rc = allowed(i, name, ns, true)) != 0) return rc;
    if (i->sb->flags & SB_RDONLY) return -EROFS;
    mutex_lock(&i->lock);
    struct xattr **pp = &i->xattrs;
    while (*pp && strcmp((*pp)->name, name)) pp = &(*pp)->next;
    if (!*pp) {
        rc = -ENODATA;
    } else {
        struct xattr *x = *pp;
        *pp = x->next;
        kfree(x->name); kfree(x->val); kfree(x);
        inode_touch(i, false);
        if (i->ops && i->ops->xattr_commit) rc = i->ops->xattr_commit(i);
    }
    mutex_unlock(&i->lock);
    return rc;
}

void xattr_free(struct inode *i) {
    while (i->xattrs) {
        struct xattr *x = i->xattrs;
        i->xattrs = x->next;
        kfree(x->name); kfree(x->val); kfree(x);
    }
}

int xattr_load(struct inode *i, const char *name, const void *val, size_t len) {
    char *nm = kmalloc(strlen(name) + 1);
    void *v = kmalloc(len ? len : 1);
    struct xattr *x = kmalloc(sizeof(*x));

    if (!nm || !v || !x) { kfree(nm); kfree(v); kfree(x); return -ENOMEM; }
    strcpy(nm, name);
    memcpy(v, val, len);
    x->name = nm; x->val = v; x->len = len;
    x->next = i->xattrs;
    i->xattrs = x;
    return 0;
}

/* Oldest first, the order they were created in. */
int xattr_each(struct inode *i, int (*fn)(void *ctx, const char *name, const void *val, size_t len), void *ctx) {
    size_t n = 0;

    for (struct xattr *x = i->xattrs; x; x = x->next) n++;
    for (size_t k = n; k-- > 0;) {
        struct xattr *x = i->xattrs;
        int rc;

        for (size_t j = 0; j < k; j++) x = x->next;
        if ((rc = fn(ctx, x->name, x->val, x->len)) != 0) return rc;
    }
    return 0;
}
