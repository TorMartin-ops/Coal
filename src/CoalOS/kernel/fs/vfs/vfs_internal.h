/* Shared by the VFS core files (dcache.c, namei.c, vfs.c, legacy.c); not a public interface. */
#ifndef VFS_INTERNAL_H
#define VFS_INTERNAL_H

#include <kernel/fs/vfs/vfs.h>
#include <kernel/sync/spinlock.h>

extern spinlock_t dcache_lock;          /* dentry and mount reference counts, hash, child lists, mount links */

extern const struct inode_ops legacy_inode_ops;
struct inode *legacy_root_inode(struct super_block *sb);

void mnt_get_locked(struct mount *m);   /* dcache_lock held */
void mnt_put(struct mount *m);
void dcache_init(void);
void dcache_purge_sb(struct super_block *sb);
struct dentry *d_walk_cached(struct dentry *from, const char **pp);
int  inode_permission_as(const struct inode *i, int mask, uint32_t uid, uint32_t gid, uint64_t caps);
uint64_t fs_caps(void);                         /* the effective capabilities of the caller */
void d_exchange(struct dentry *a, struct dentry *b);

/** Child lookup with dir->inode->lock already held. */
int  lookup_child_locked(struct dentry *dir, const char *name, size_t len, struct dentry **out);
/** Crosses mount points downwards; p keeps one reference on each of its parts. */
void follow_mount(struct path *p);

#endif
