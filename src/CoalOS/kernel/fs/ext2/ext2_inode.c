/**
 * @file ext2_inode.c
 * @brief ext2 inodes: the in-memory inode cache, reading and writing the inode table, the block map (direct,
 *        indirect, double and triple indirect), freeing blocks on truncate and delete, and the orphan list.
 *
 * Every inode number has at most one in-memory inode, found through a hash, so hard links share state. The inode
 * table entry is rewritten (into the block cache) after each change, so a reload always sees the latest state and
 * eviction needs no write-back of the inode itself. Mode, owner, link count and times are guarded by the per-inode
 * spinlock; the block map and size by the inode mutex.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/scheduler.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

static uint32_t ihash_of(uint32_t ino) { return ino * 2654435761u >> (32 - EXT2_HASH_BITS); }

/* ---- inode hash ------------------------------------------------------------------------------------------- */

/* The in-memory inode `ino` with a new reference. NULL if there is none; *dying is set when one is on its way out. */
static struct inode *ihash_find(struct ext2_sb_info *sbi, uint32_t ino, bool *dying) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->ihash_lock);
    struct inode *found = NULL;

    *dying = false;
    for (struct inode *i = sbi->ihash[ihash_of(ino)]; i; i = EI(i)->hnext) {
        int refs;

        if (i->ino != ino) continue;
        refs = __atomic_load_n(&i->refs, __ATOMIC_RELAXED);
        while (refs > 0 && !__atomic_compare_exchange_n(&i->refs, &refs, refs + 1, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) { }
        if (refs > 0) found = i; else *dying = true;
        break;
    }
    spinlock_release_irqrestore(&sbi->ihash_lock, fl);
    return found;
}

static void ihash_remove(struct ext2_sb_info *sbi, struct inode *i) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->ihash_lock);

    for (struct inode **pp = &sbi->ihash[ihash_of((uint32_t)i->ino)]; *pp; pp = &EI(*pp)->hnext)
        if (*pp == i) { *pp = EI(i)->hnext; sbi->ninodes--; break; }
    spinlock_release_irqrestore(&sbi->ihash_lock, fl);
}

/* Publishes i. Returns 0, or 1 with *other set (referenced) when the number has an inode already, or -EAGAIN when the
 * old one is on its way out. */
static int ihash_insert(struct ext2_sb_info *sbi, struct inode *i, struct inode **other) {
    uintptr_t fl = spinlock_acquire_irqsave(&sbi->ihash_lock);
    uint32_t h = ihash_of((uint32_t)i->ino);
    int rc = 0;

    for (struct inode *j = sbi->ihash[h]; j; j = EI(j)->hnext) {
        if (j->ino != i->ino) continue;
        if (__atomic_load_n(&j->refs, __ATOMIC_RELAXED) > 0) { iget(j); *other = j; rc = 1; } else rc = -EAGAIN;
        break;
    }
    if (rc == 0) {
        EI(i)->hnext = sbi->ihash[h];
        sbi->ihash[h] = i;
        sbi->ninodes++;
    }
    spinlock_release_irqrestore(&sbi->ihash_lock, fl);
    return rc;
}

/* ---- inode table -------------------------------------------------------------------------------------------- */

uint32_t ext2_itable_blk(const struct ext2_sb_info *sbi, uint32_t ino) {
    uint32_t g = (ino - 1) / sbi->inodes_per_group, idx = (ino - 1) % sbi->inodes_per_group;

    return sbi->grp[g].inode_table + idx * sbi->inode_size / sbi->bs;
}

/* The cached block holding inode ino and the offset of its slot. */
static struct ebuf *inode_slot(struct ext2_sb_info *sbi, uint32_t ino, uint32_t *off) {
    if (ino == 0 || ino > sbi->inodes_count) return NULL;
    *off = ((ino - 1) % sbi->inodes_per_group) * sbi->inode_size % sbi->bs;
    return eb_get_ahead(sbi, ext2_itable_blk(sbi, ino), sbi->grp[(ino - 1) / sbi->inodes_per_group].inode_table +
                        (sbi->inodes_per_group * sbi->inode_size + sbi->bs - 1) / sbi->bs);
}

static void rdev_decode(struct inode *i, const uint32_t *blk) {
    if (blk[0]) i->rdev = ((blk[0] >> 8) & 0xfff) << 8 | (blk[0] & 0xff);       /* old 16-bit encoding */
    else i->rdev = blk[1];                                                      /* already the 32-bit form */
}

static void rdev_encode(const struct inode *i, uint32_t *blk) {
    uint32_t major = (i->rdev >> 8) & 0xfff, minor = (i->rdev & 0xff) | ((i->rdev >> 12) & 0xffff00);

    memset(blk, 0, EXT2_N_BLOCKS * sizeof(*blk));
    if (major < 256 && minor < 256) blk[0] = major << 8 | minor;
    else blk[1] = i->rdev;
}

static struct inode *alloc_mem_inode(struct ext2_sb_info *sbi, uint32_t ino, uint32_t mode) {
    struct inode *i = inode_alloc(sbi->sb, &ext2_iops, mode);
    struct ext2_inode_info *ei = i ? kmalloc(sizeof(*ei)) : NULL;

    if (!ei) { if (i) kfree(i); return NULL; }
    memset(ei, 0, sizeof(*ei));
    spinlock_init(&ei->flock);
    ei->sbi = sbi;
    i->priv = ei;
    i->ino = ino;
    i->nlink = 0;
    return i;
}

static void free_mem_inode(struct inode *i) {
    xattr_free(i);
    kfree(i->priv);
    kfree(i);
}

static int read_inode(struct ext2_sb_info *sbi, uint32_t ino, bool allow_dead, struct inode **out) {
    uint32_t off;
    struct ebuf *b = inode_slot(sbi, ino, &off);
    const struct ext2_raw_inode *raw;
    struct inode *i;
    struct ext2_inode_info *ei;
    uint32_t mode;

    if (!b) return ino == 0 || ino > sbi->inodes_count ? -EINVAL : -EIO;
    raw = (const struct ext2_raw_inode *)(b->data + off);
    mode = raw->mode;
    switch (mode & S_IFMT) {
    case S_IFREG: case S_IFDIR: case S_IFLNK: case S_IFCHR: case S_IFBLK: case S_IFIFO: case S_IFSOCK: break;
    default: eb_put(sbi, b); LOG_ERROR("inode %u has bad mode %o", ino, mode); return -EIO;
    }
    if (raw->links_count == 0 && !allow_dead) { eb_put(sbi, b); return -EIO; }
    i = alloc_mem_inode(sbi, ino, mode);
    if (!i) { eb_put(sbi, b); return -ENOMEM; }
    ei = EI(i);
    i->uid = raw->uid | (uint32_t)raw->uid_high << 16;
    i->gid = raw->gid | (uint32_t)raw->gid_high << 16;
    i->nlink = raw->links_count;
    i->size = raw->size;
    if (S_ISREG(mode) && (sbi->ro_compat & EXT2_FEATURE_RO_COMPAT_LARGE_FILE)) i->size |= (int64_t)raw->size_high << 32;
    i->atime = (struct ktime){ raw->atime, 0 };
    i->ctime = (struct ktime){ raw->ctime, 0 };
    i->mtime = (struct ktime){ raw->mtime, 0 };
    memcpy(ei->blk, raw->block, sizeof(ei->blk));
    ei->flags = raw->flags;
    ei->dtime = raw->dtime;
    ei->generation = raw->generation;
    ei->file_acl = raw->file_acl;
    ei->i_blocks = raw->blocks;
    if (S_ISCHR(mode) || S_ISBLK(mode)) rdev_decode(i, ei->blk);
    if (S_ISREG(mode)) ext2_pages_adopt(i);
    eb_put(sbi, b);
    if (ei->file_acl && ext2_xattr_load(i)) { free_mem_inode(i); return -ENOMEM; }
    *out = i;
    return 0;
}

/* iget without waiting: -EAGAIN when the inode is on its way out (its eviction may need a lock the caller holds). */
static int iget_try(struct ext2_sb_info *sbi, uint32_t ino, bool allow_dead, struct inode **out) {
    bool dying;
    struct inode *i = ihash_find(sbi, ino, &dying), *fresh, *other = NULL;
    int rc;

    if (i) { *out = i; return 0; }
    if (dying) return -EAGAIN;
    rc = read_inode(sbi, ino, allow_dead, &fresh);
    if (rc) return rc;
    rc = ihash_insert(sbi, fresh, &other);
    if (rc == 0) { *out = fresh; return 0; }
    free_mem_inode(fresh);                                  /* lost a race: use the winner, or wait for a dying one */
    if (rc == 1) { *out = other; return 0; }
    return -EAGAIN;
}

static int iget_flags(struct ext2_sb_info *sbi, uint32_t ino, bool allow_dead, struct inode **out) {
    int rc;

    while ((rc = iget_try(sbi, ino, allow_dead, out)) == -EAGAIN) yield();
    return rc;
}

int ext2_iget(struct ext2_sb_info *sbi, uint32_t ino, struct inode **out) { return iget_flags(sbi, ino, false, out); }

/* Copies the in-memory state into the inode table entry. */
int ext2_write_inode(struct inode *i) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    struct ext2_inode_info *ei = EI(i);
    struct ext2_raw_inode *raw;
    uint32_t off;
    struct ebuf *b;
    uintptr_t fl;

    if (sbi->rdonly) return 0;
    b = inode_slot(sbi, (uint32_t)i->ino, &off);
    if (!b) return -EIO;
    raw = (struct ext2_raw_inode *)(b->data + off);
    fl = spinlock_acquire_irqsave(&ei->flock);
    raw->mode = (uint16_t)i->mode;
    raw->uid = (uint16_t)i->uid;
    raw->uid_high = (uint16_t)(i->uid >> 16);
    raw->gid = (uint16_t)i->gid;
    raw->gid_high = (uint16_t)(i->gid >> 16);
    raw->size = (uint32_t)i->size;
    raw->size_high = S_ISREG(i->mode) ? (uint32_t)((uint64_t)i->size >> 32) : 0;
    raw->atime = (uint32_t)i->atime.sec;
    raw->ctime = (uint32_t)i->ctime.sec;
    raw->mtime = (uint32_t)i->mtime.sec;
    raw->dtime = ei->dtime;
    raw->links_count = (uint16_t)i->nlink;
    raw->blocks = ei->i_blocks;
    raw->flags = ei->flags;
    raw->generation = ei->generation;
    raw->file_acl = ei->file_acl;
    memcpy(raw->block, ei->blk, sizeof(raw->block));
    spinlock_release_irqrestore(&ei->flock, fl);
    eb_dirty(sbi, b);
    eb_put(sbi, b);
    return 0;
}

/* i is about to lose a name, which block `until` gives to another inode. On the disk it stays as it is until that block is
 * out, also when it has other names: they can go before the next flush, and then it would be dead while the disk still has
 * this one. Its data goes to the disk first if some of it is not there yet: the blocks would show what they held before if
 * the power went while the disk still has the old inode. An inode that no flush has seen is not on the disk, and needs
 * none of this (*out is left NULL). */
int ext2_hold_inode(struct inode *i, uint32_t until, struct ebuf_hold **out) {
    struct ext2_sb_info *sbi = EI(i)->sbi;

    *out = NULL;
    if (EI(i)->born && EI(i)->born == sbi->bc_seq) return 0;
    if (S_ISREG(i->mode)) {
        uint32_t short_of = sbi->bc_nomem;
        int rc;

        mutex_lock(&i->lock);
        rc = ext2_writeback(sbi, i);
        mutex_unlock(&i->lock);
        if (rc && sbi->bc_nomem != short_of) return -ENOMEM;       /* a disk that fails does not keep a file from being replaced */
    }
    return eb_hold(sbi, ext2_itable_blk(sbi, (uint32_t)i->ino), (((uint32_t)i->ino - 1) % sbi->inodes_per_group) * sbi->inode_size % sbi->bs,
                   sbi->inode_size, until, out);
}

void ext2_touch(struct inode *i, bool mtime) {
    struct ktime now;
    uintptr_t fl;

    ktime_now(&now);
    fl = spinlock_acquire_irqsave(&EI(i)->flock);
    if (mtime) i->mtime = now;
    i->ctime = now;
    spinlock_release_irqrestore(&EI(i)->flock, fl);
}

void ext2_nlink_add(struct inode *i, int delta) {
    uintptr_t fl = spinlock_acquire_irqsave(&EI(i)->flock);

    i->nlink = (uint32_t)((int)i->nlink + delta);
    spinlock_release_irqrestore(&EI(i)->flock, fl);
}

void ext2_nlink_set(struct inode *i, uint32_t n) {
    uintptr_t fl = spinlock_acquire_irqsave(&EI(i)->flock);

    i->nlink = n;
    spinlock_release_irqrestore(&EI(i)->flock, fl);
}

/* A new inode on disk and in memory, owned by the caller (one reference). The names that give it a link come later. */
struct inode *ext2_new_inode(struct inode *dir, uint32_t mode, uint32_t rdev, int *err) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    struct inode *i, *other;
    struct ebuf *b;
    uint32_t ino, off;
    int rc = ext2_alloc_ino(sbi, dir, S_ISDIR(mode), &ino);

    if (rc) { *err = rc; return NULL; }
    b = inode_slot(sbi, ino, &off);
    if (!b) { ext2_free_ino(sbi, ino, S_ISDIR(mode)); *err = -EIO; return NULL; }
    memset(b->data + off, 0, sbi->inode_size);              /* nothing of an earlier owner may survive */
    eb_unhold(sbi, b->blk, off);
    eb_dirty(sbi, b);
    eb_put(sbi, b);
    i = alloc_mem_inode(sbi, ino, mode);
    if (!i) { ext2_free_ino(sbi, ino, S_ISDIR(mode)); *err = -ENOMEM; return NULL; }
    i->uid = fs_uid();
    i->gid = fs_gid();
    if (dir->mode & S_ISGID) {                              /* a setgid directory hands its group down */
        i->gid = dir->gid;
        if (S_ISDIR(mode)) i->mode |= S_ISGID;
    }
    i->rdev = S_ISCHR(mode) || S_ISBLK(mode) ? rdev : 0;
    if (S_ISCHR(mode) || S_ISBLK(mode)) rdev_encode(i, EI(i)->blk);
    i->nlink = 1;
    if (ihash_insert(sbi, i, &other) != 0) {                /* cannot happen: a number is unhashed before it is freed */
        free_mem_inode(i);
        ext2_free_ino(sbi, ino, S_ISDIR(mode));
        *err = -EIO;
        return NULL;
    }
    EI(i)->born = sbi->bc_seq;
    EI(i)->goal = sbi->grp[(ino - 1) / sbi->inodes_per_group].first_block;
    ext2_write_inode(i);
    return i;
}

/* Whether i_block holds block numbers (not a device number or the text of a fast symbolic link). */
static bool has_blocks(const struct inode *i) {
    return S_ISREG(i->mode) || S_ISDIR(i->mode) || (S_ISLNK(i->mode) && EI(i)->i_blocks);
}

/* ---- block map ------------------------------------------------------------------------------------------------ */

/* Path through the block map for logical block lblk: offsets into i_block, then into each indirect block. */
static int block_path(const struct ext2_sb_info *sbi, uint32_t lblk, uint32_t off[4]) {
    uint64_t apb = sbi->apb, l = lblk;

    if (l < EXT2_NDIR_BLOCKS) { off[0] = lblk; return 1; }
    l -= EXT2_NDIR_BLOCKS;
    if (l < apb) { off[0] = EXT2_IND_BLOCK; off[1] = (uint32_t)l; return 2; }
    l -= apb;
    if (l < apb * apb) { off[0] = EXT2_DIND_BLOCK; off[1] = (uint32_t)(l / apb); off[2] = (uint32_t)(l % apb); return 3; }
    l -= apb * apb;
    if (l < apb * apb * apb) {
        off[0] = EXT2_TIND_BLOCK;
        off[1] = (uint32_t)(l / (apb * apb));
        off[2] = (uint32_t)(l / apb % apb);
        off[3] = (uint32_t)(l % apb);
        return 4;
    }
    return -EFBIG;
}

/* Physical block of logical block lblk (0 for a hole). With create, missing blocks (and the indirect blocks on the
 * way) are allocated near the file's last one. The inode mutex is held; the inode table is updated if it changed. */
int ext2_bmap(struct inode *i, uint32_t lblk, bool create, uint32_t *out) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    struct ext2_inode_info *ei = EI(i);
    uint32_t off[4], *slot;
    struct ebuf *parent = NULL;
    bool changed = false;
    uint32_t need[8], nneed = 0;                            /* blocks that must be on the disk before the inode */
    int depth = block_path(sbi, lblk, off), rc = 0;

    *out = 0;
    if (depth < 0) return create ? depth : 0;
    slot = &ei->blk[off[0]];
    for (int d = 0; d < depth; d++) {
        uint32_t blk;
        struct ebuf *next;

        if (d) slot = (uint32_t *)parent->data + off[d];
        blk = *slot;
        if (!blk) {
            uint32_t goal = ei->goal ? ei->goal + 1 : 0;

            if (!create) break;
            if (!goal && lblk) {                            /* reopened file: continue after its previous block */
                uint32_t prev;

                if (ext2_bmap(i, lblk - 1, false, &prev) == 0 && prev) goal = prev + 1;
            }
            rc = ext2_alloc_block(sbi, goal, &blk);
            if (rc) break;
            ei->goal = blk;
            ei->i_blocks += sbi->bs / 512;
            if (d < depth - 1) {
                next = eb_new(sbi, blk);                    /* a new indirect block starts empty */
                if (!next || eb_first(sbi, next, EB_FIRST_ZERO)) { eb_put(sbi, next); ext2_free_blocks(sbi, blk, 1); ei->i_blocks -= sbi->bs / 512; rc = -EIO; break; }
            } else next = NULL;
            *slot = blk;
            if (parent) {
                eb_dirty(sbi, parent);
                eb_order(sbi, parent->blk, ext2_bbitmap_blk(sbi, blk));         /* the bit before the pointer */
                need[nneed++] = parent->blk;                                    /* the pointer before the size and block count */
            } else {
                changed = true;
                need[nneed++] = ext2_bbitmap_blk(sbi, blk);
            }
            if (next) { eb_put(sbi, parent); parent = next; continue; }
        }
        if (d == depth - 1) { *out = blk; break; }
        next = eb_get(sbi, blk);
        if (!next) { rc = -EIO; break; }
        eb_put(sbi, parent);
        parent = next;
    }
    eb_put(sbi, parent);
    if (changed || nneed) {
        ext2_write_inode(i);
        for (uint32_t k = 0; k < nneed; k++) eb_order(sbi, ext2_itable_blk(sbi, (uint32_t)i->ino), need[k]);
    }
    return rc;
}

struct runs {
    struct { uint32_t start, n; } *r;
    uint32_t cnt, cap, total;
};

/* Remembers a block to free; adjacent blocks form one run. Without memory it is freed on the spot. */
static void run_add(struct ext2_sb_info *sbi, struct runs *rl, uint32_t blk) {
    rl->total++;
    if (rl->cnt && rl->r[rl->cnt - 1].start + rl->r[rl->cnt - 1].n == blk) { rl->r[rl->cnt - 1].n++; return; }
    if (rl->cnt == rl->cap) {
        uint32_t cap = rl->cap ? rl->cap * 2 : 32;
        void *n = kmalloc(cap * sizeof(rl->r[0]));

        if (!n) { ext2_free_blocks(sbi, blk, 1); return; }
        if (rl->r) { memcpy(n, rl->r, rl->cnt * sizeof(rl->r[0])); kfree(rl->r); }
        rl->r = n;
        rl->cap = cap;
    }
    rl->r[rl->cnt].start = blk;
    rl->r[rl->cnt++].n = 1;
}

/* Detaches the blocks at or after logical block `keep` from the indirect block blk (level 1 holds data blocks, whose
 * first logical number is base). *empty tells the caller that nothing is left in it. */
static int detach_indirect(struct ext2_sb_info *sbi, struct runs *rl, uint32_t blk, int level, uint64_t base, uint64_t keep, bool *empty) {
    struct ebuf *b = eb_get(sbi, blk);
    uint64_t span = 1;
    bool all_gone = true, changed = false;
    uint32_t *p;

    if (!b) return -EIO;
    for (int k = 1; k < level; k++) span *= sbi->apb;
    p = (uint32_t *)b->data;
    for (uint32_t e = 0; e < sbi->apb; e++) {
        uint64_t cbase = base + (uint64_t)e * span;

        if (!p[e]) continue;
        if (cbase + span <= keep) { all_gone = false; continue; }       /* wholly before the cut */
        if (level == 1) {
            eb_dirty(sbi, b);
            eb_order_weak(sbi, ext2_bbitmap_blk(sbi, p[e]), blk);                    /* the pointer goes before the block is freed */
            run_add(sbi, rl, p[e]);
            p[e] = 0;
            changed = true;
        } else {
            bool child_empty = false;
            int rc = detach_indirect(sbi, rl, p[e], level - 1, cbase, keep, &child_empty);

            if (rc) { all_gone = false; continue; }
            if (child_empty) {
                eb_dirty(sbi, b);
                eb_order_weak(sbi, ext2_bbitmap_blk(sbi, p[e]), blk);
                run_add(sbi, rl, p[e]);
                p[e] = 0;
                changed = true;
            }
            else all_gone = false;
        }
    }
    if (changed) eb_dirty(sbi, b);
    eb_put(sbi, b);
    *empty = all_gone;
    return 0;
}

/* Frees every block from logical block first_free on. The inode table is written before the bitmaps, so a crash
 * between the two leaks blocks (which fsck finds) instead of leaving a file that points at free blocks. */
int ext2_truncate_blocks(struct inode *i, uint32_t first_free) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    struct ext2_inode_info *ei = EI(i);
    struct runs rl = { 0 };
    uint64_t base = EXT2_NDIR_BLOCKS, span = sbi->apb;
    int rc = 0;

    for (uint32_t d = first_free; d < EXT2_NDIR_BLOCKS; d++)
        if (ei->blk[d]) { run_add(sbi, &rl, ei->blk[d]); ei->blk[d] = 0; }
    for (int level = 1; level <= 3; level++, base += span, span *= sbi->apb) {
        uint32_t *root = &ei->blk[EXT2_NDIR_BLOCKS + level - 1];
        bool empty = false;

        if (!*root || first_free >= base + span) continue;
        if (detach_indirect(sbi, &rl, *root, level, base, first_free, &empty)) { rc = -EIO; continue; }
        if (empty) { run_add(sbi, &rl, *root); *root = 0; }
    }
    ei->i_blocks = ei->i_blocks > rl.total * (sbi->bs / 512) ? ei->i_blocks - rl.total * (sbi->bs / 512) : 0;
    if (first_free == 0) ei->goal = 0;
    ext2_write_inode(i);
    for (uint32_t k = 0; k < rl.cnt; k++) {
        eb_order_weak(sbi, ext2_bbitmap_blk(sbi, rl.r[k].start), ext2_itable_blk(sbi, (uint32_t)i->ino));
        ext2_free_blocks(sbi, rl.r[k].start, rl.r[k].n);
    }
    kfree(rl.r);
    return rc;
}

/* ---- orphans ------------------------------------------------------------------------------------------------------ */

/* Puts an unlinked inode that is still open on the on-disk orphan list (the chain runs through i_dtime), so a crash
 * before the last close does not leak it. */
int ext2_orphan_add(struct inode *i) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    struct ext2_inode_info *ei = EI(i);
    struct ebuf *hold;
    struct ext2_super *es;

    if (sbi->rdonly) return 0;
    mutex_lock(&sbi->sb_lock);
    es = ext2_sb_get(sbi, &hold);
    if (es) {
        ei->orphan = true;
        ei->dtime = es->last_orphan;
        es->last_orphan = (uint32_t)i->ino;
        eb_dirty(sbi, hold);
        eb_put(sbi, hold);
        ext2_write_inode(i);
    }
    mutex_unlock(&sbi->sb_lock);
    return es ? 0 : -EIO;
}

/* Takes i off the orphan list; its i_dtime still holds the next entry. */
static void orphan_del(struct inode *i) {
    struct ext2_sb_info *sbi = EI(i)->sbi;
    uint32_t next = EI(i)->dtime, cur;
    struct ebuf *hold;
    struct ext2_super *es;
    bool again;

    if (!EI(i)->orphan) return;
    do {
        again = false;
        mutex_lock(&sbi->sb_lock);
        es = ext2_sb_get(sbi, &hold);
        if (!es) { mutex_unlock(&sbi->sb_lock); return; }
        cur = es->last_orphan;
        if (cur == i->ino) {
            es->last_orphan = next;
            eb_dirty(sbi, hold);
        } else {
            for (uint32_t guard = sbi->inodes_count; cur && guard--; ) {
                struct inode *p;
                uint32_t after;
                int rc = iget_try(sbi, cur, true, &p);

                if (rc == -EAGAIN) { again = true; break; }   /* its eviction waits for sb_lock: let go of it, then retry */
                if (rc) break;
                after = EI(p)->dtime;
                if (after == i->ino) { EI(p)->dtime = next; ext2_write_inode(p); iput(p); break; }
                iput(p);
                cur = after;
            }
        }
        eb_put(sbi, hold);
        mutex_unlock(&sbi->sb_lock);
        if (again) yield();
    } while (again);
    EI(i)->orphan = false;
}

/* Mount: finish the deletion of every inode that was unlinked but still open at the last shutdown or crash. */
int ext2_orphan_cleanup(struct ext2_sb_info *sbi) {
    unsigned done = 0;

    for (;;) {
        struct ebuf *hold;
        struct ext2_super *es = ext2_sb_get(sbi, &hold);
        uint32_t ino, next;
        struct inode *i;

        if (!es) return -EIO;
        ino = es->last_orphan;
        eb_put(sbi, hold);
        if (!ino) break;
        if (ino > sbi->inodes_count || iget_flags(sbi, ino, true, &i)) {
            es = ext2_sb_get(sbi, &hold);
            if (es) { es->last_orphan = 0; eb_dirty(sbi, hold); eb_put(sbi, hold); }
            LOG_ERROR("orphan list damaged at inode %u: dropped", ino);
            break;
        }
        next = EI(i)->dtime;
        EI(i)->orphan = true;
        if (i->nlink == 0) {
            iput(i);                                        /* the last reference ends the deletion: evict does the work */
            done++;
        } else {                                            /* linked again: just leave the list */
            es = ext2_sb_get(sbi, &hold);
            if (es) { es->last_orphan = next; eb_dirty(sbi, hold); eb_put(sbi, hold); }
            EI(i)->orphan = false;
            iput(i);
        }
    }
    if (done) LOG_INFO("freed %u orphaned inode%s", done, done == 1 ? "" : "s");
    return 0;
}

/* ---- eviction -------------------------------------------------------------------------------------------------------- */

void ext2_evict(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    bool live = !sbi->dead && !sbi->rdonly && !sbi->shut;
    bool last = i == sbi->root;

    if (live && i->nlink == 0) {
        struct ktime now;

        ext2_drop_pages(i);
        i->size = 0;
        if (has_blocks(i)) ext2_truncate_blocks(i, 0);
        if (ei->file_acl) {
            uint32_t acl = ei->file_acl;

            ei->file_acl = 0;
            ext2_write_inode(i);
            eb_order_weak(sbi, ext2_bbitmap_blk(sbi, acl), ext2_itable_blk(sbi, (uint32_t)i->ino));     /* the pointer goes first */
            ext2_free_blocks(sbi, acl, 1);
        }
        ktime_now(&now);
        orphan_del(i);
        ei->dtime = (uint32_t)now.sec;
        ext2_write_inode(i);
        ihash_remove(sbi, i);
        ext2_free_ino(sbi, (uint32_t)i->ino, S_ISDIR(i->mode));
    } else {
        /* The file's pages stay in the cache: they are keyed by inode number, the next in-memory inode of the file
         * adopts them (ext2_pages_adopt) and a sync finds the dirty ones through the cache's dirty list. Writing them
         * here made every file that left the dentry cache a disk command of its own, and dropping them turned the
         * next write to the file into a disk read. */
        ihash_remove(sbi, i);
    }
    kfree(ei);
    i->priv = NULL;
    if (last) {                                             /* the root goes last: nothing refers to the volume any more */
        eb_free_all(sbi);
        kfree(sbi->grp);
        kfree(sbi);
    }
}
