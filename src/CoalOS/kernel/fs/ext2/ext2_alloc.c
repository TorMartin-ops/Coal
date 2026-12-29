/**
 * @file ext2_alloc.c
 * @brief Block and inode allocation: the bitmaps of the block groups and the free counts that go with them.
 *
 * Each group has a mutex over its two bitmaps and its counters; only one group lock is held at a time, so
 * allocations in different groups run in parallel. The counters live in memory and are copied into the group
 * descriptor block (dirtying it) on every change; the superblock totals are summed when the volume is flushed.
 */
#define LOG_MODULE "ext2"
#include <kernel/process/cred.h>
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include <kernel/memory/kmalloc.h>
#include "ext2_priv.h"

/* A block or inode that was freed is not handed out again before the flush that records the freeing has finished.
 * Otherwise a file whose unlink has not reached the disk yet could find its blocks overwritten by a new owner, or its
 * inode slot reused, and a power cut would leave a durable file with foreign contents. When nothing else is free, the
 * pending ones are used anyway (the space is worth more than the window). */

/* Copies the counters of group g into its descriptor and dirties it. The group lock is held. */
static int gd_store(struct ext2_sb_info *sbi, uint32_t g) {
    uint32_t per = sbi->bs / sizeof(struct ext2_gd);
    struct ebuf *b = eb_get(sbi, sbi->first_data_block + 1 + g / per);
    struct ext2_gd *gd;

    if (!b) return -EIO;
    gd = (struct ext2_gd *)b->data + g % per;
    gd->free_blocks_count = (uint16_t)sbi->grp[g].free_blocks;
    gd->free_inodes_count = (uint16_t)sbi->grp[g].free_inodes;
    gd->used_dirs_count = (uint16_t)sbi->grp[g].used_dirs;
    eb_dirty(sbi, b);
    eb_put(sbi, b);
    return 0;
}

static bool bit_test(const uint8_t *bm, uint32_t i) { return bm[i >> 3] >> (i & 7) & 1; }
static void bit_set(uint8_t *bm, uint32_t i) { bm[i >> 3] |= (uint8_t)(1u << (i & 7)); }
static void bit_clear(uint8_t *bm, uint32_t i) { bm[i >> 3] &= (uint8_t)~(1u << (i & 7)); }

static bool pending(const struct ext2_pend *p, uint32_t i) { return (p->map && bit_test(p->map, i)) || (i >= p->lo && i < p->hi); }

/* First clear bit in [from, to) that is not pending, or `to`. No bit below *low is clear, so the scan starts
 * there at the earliest, and a scan that started there moves *low up to the first clear bit it met: a new file's
 * goal is the start of its group, and without the bound every allocation walked over all the blocks in use. */
static uint32_t find_zero(const uint8_t *bm, const struct ext2_pend *pend, uint32_t from, uint32_t to, uint32_t *low) {
    bool bound = from <= *low;                              /* everything from the bound up to the result is seen */

    for (uint32_t i = MAX(from, *low); i < to; ) {
        if ((i & 7) == 0 && bm[i >> 3] == 0xFF) { i += 8; continue; }
        if (!bit_test(bm, i)) {
            if (bound) { *low = i; bound = false; }
            if (!pend || !(pending(&pend[0], i) || pending(&pend[1], i))) return i;
        }
        i++;
    }
    if (bound && to > *low) *low = to;
    return to;
}

/* Records bits [from, from + n) as freed in the current epoch. Without memory for the map the range that spans them is held
 * back instead: more than need be, but no block of a file whose end is not on the disk yet gets a new owner. */
static void pend_mark(struct ext2_pend *p, uint32_t nbits, uint32_t from, uint32_t n) {
    if (!p->map) {
        p->map = kmalloc((nbits + 7) / 8);
        if (!p->map) {
            p->lo = p->hi ? MIN(p->lo, from) : from;
            p->hi = MAX(p->hi, from + n);
            return;
        }
        memset(p->map, 0, (nbits + 7) / 8);
    }
    for (uint32_t k = 0; k < n; k++) bit_set(p->map, from + k);
}

/* The epoch p[0] ends: what it holds joins p[1]. */
static void pend_shift(struct ext2_pend p[2], uint32_t nbits) {
    if (p[0].hi) {
        p[1].lo = p[1].hi ? MIN(p[1].lo, p[0].lo) : p[0].lo;
        p[1].hi = MAX(p[1].hi, p[0].hi);
    }
    if (!p[1].map) p[1].map = p[0].map;
    else if (p[0].map) {
        for (uint32_t i = 0; i < (nbits + 7) / 8; i++) p[1].map[i] |= p[0].map[i];
        kfree(p[0].map);
    }
    p[0] = (struct ext2_pend){ 0 };
}

static void pend_clear(struct ext2_pend *p) {
    kfree(p->map);
    *p = (struct ext2_pend){ 0 };
}

void ext2_alloc_commit_begin(struct ext2_sb_info *sbi) {
    for (uint32_t g = 0; g < sbi->ngroups; g++) {
        struct ext2_group *grp = &sbi->grp[g];

        mutex_lock(&grp->lock);
        pend_shift(grp->pend_b, grp->nblocks);
        pend_shift(grp->pend_i, sbi->inodes_per_group);
        mutex_unlock(&grp->lock);
    }
}

void ext2_alloc_commit_end(struct ext2_sb_info *sbi) {
    for (uint32_t g = 0; g < sbi->ngroups; g++) {
        struct ext2_group *grp = &sbi->grp[g];

        mutex_lock(&grp->lock);
        pend_clear(&grp->pend_b[1]);
        pend_clear(&grp->pend_i[1]);
        mutex_unlock(&grp->lock);
    }
}

void ext2_alloc_free_maps(struct ext2_sb_info *sbi) {
    for (uint32_t g = 0; g < sbi->ngroups; g++)
        for (int k = 0; k < 2; k++) { kfree(sbi->grp[g].pend_b[k].map); kfree(sbi->grp[g].pend_i[k].map); }
}

uint32_t ext2_bbitmap_blk(const struct ext2_sb_info *sbi, uint32_t blk) {
    return sbi->grp[(blk - sbi->first_data_block) / sbi->blocks_per_group].block_bitmap;
}

uint64_t ext2_free_blocks_total(const struct ext2_sb_info *sbi) {
    uint64_t n = 0;

    for (uint32_t g = 0; g < sbi->ngroups; g++) n += sbi->grp[g].free_blocks;
    return n;
}

uint64_t ext2_free_inodes_total(const struct ext2_sb_info *sbi) {
    uint64_t n = 0;

    for (uint32_t g = 0; g < sbi->ngroups; g++) n += sbi->grp[g].free_inodes;
    return n;
}

/* Takes one block of group g, preferring the bit `want`. */
static int take_block(struct ext2_sb_info *sbi, uint32_t g, uint32_t want, bool honor, uint32_t *out) {
    struct ext2_group *grp = &sbi->grp[g];
    struct ebuf *b;
    uint32_t bit;
    int rc = -ENOSPC;

    mutex_lock(&grp->lock);
    if (grp->free_blocks == 0) goto out;
    b = eb_get(sbi, grp->block_bitmap);
    if (!b) { rc = -EIO; goto out; }
    bit = find_zero(b->data, honor ? grp->pend_b : NULL, want, grp->nblocks, &grp->low_b);
    if (bit == grp->nblocks && want) {                      /* nothing behind the goal: look in front of it */
        bit = find_zero(b->data, honor ? grp->pend_b : NULL, 0, want, &grp->low_b);
        if (bit == want) bit = grp->nblocks;
    }
    if (bit < grp->nblocks) {
        bit_set(b->data, bit);
        grp->free_blocks--;
        eb_dirty(sbi, b);
        rc = gd_store(sbi, g);
        *out = grp->first_block + bit;
    }
    eb_put(sbi, b);
out:
    mutex_unlock(&grp->lock);
    return rc;
}

int ext2_alloc_block(struct ext2_sb_info *sbi, uint32_t goal, uint32_t *out) {
    uint32_t g0, want;

    if (fs_uid() != 0 && !capable(CAP_SYS_RESOURCE) && ext2_free_blocks_total(sbi) <= sbi->r_blocks) return -ENOSPC;
    if (goal < sbi->first_data_block || goal >= sbi->blocks_count) goal = sbi->first_data_block;
    g0 = (goal - sbi->first_data_block) / sbi->blocks_per_group;
    want = goal - sbi->grp[g0].first_block;
    for (int honor = 1; honor >= 0; honor--) {
        for (uint32_t k = 0; k < sbi->ngroups; k++) {
            int rc = take_block(sbi, (g0 + k) % sbi->ngroups, k ? 0 : want, honor, out);

            if (rc != -ENOSPC) return rc;
        }
    }
    return -ENOSPC;
}

void ext2_free_blocks(struct ext2_sb_info *sbi, uint32_t start, uint32_t n) {
    while (n) {
        uint32_t g, bit, run;
        struct ext2_group *grp;
        struct ebuf *b;

        if (start < sbi->first_data_block || start >= sbi->blocks_count) { LOG_ERROR("freeing block %u outside the volume", start); return; }
        g = (start - sbi->first_data_block) / sbi->blocks_per_group;
        grp = &sbi->grp[g];
        bit = start - grp->first_block;
        run = MIN(n, grp->nblocks - bit);
        eb_forget(sbi, start, run);                         /* a cached copy must never reach a block with a new owner */
        mutex_lock(&grp->lock);
        b = eb_get(sbi, grp->block_bitmap);
        if (!b) { mutex_unlock(&grp->lock); return; }
        for (uint32_t k = 0; k < run; k++) {
            if (!bit_test(b->data, bit + k)) { LOG_ERROR("block %u freed twice", start + k); continue; }
            bit_clear(b->data, bit + k);
            grp->free_blocks++;
        }
        if (bit < grp->low_b) grp->low_b = bit;
        pend_mark(&grp->pend_b[0], grp->nblocks, bit, run);
        eb_dirty(sbi, b);
        eb_put(sbi, b);
        gd_store(sbi, g);
        mutex_unlock(&grp->lock);
        start += run;
        n -= run;
    }
}

/* Takes one inode number of group g. */
static int take_ino(struct ext2_sb_info *sbi, uint32_t g, bool is_dir, bool honor, uint32_t *out) {
    struct ext2_group *grp = &sbi->grp[g];
    struct ebuf *b;
    uint32_t from = g == 0 ? sbi->first_ino - 1 : 0, bit;
    int rc = -ENOSPC;

    mutex_lock(&grp->lock);
    if (grp->free_inodes == 0) goto out;
    b = eb_get(sbi, grp->inode_bitmap);
    if (!b) { rc = -EIO; goto out; }
    if (grp->low_i < from) grp->low_i = from;               /* the reserved inodes are never handed out: nothing to find below */
    bit = find_zero(b->data, honor ? grp->pend_i : NULL, from, sbi->inodes_per_group, &grp->low_i);
    if (bit < sbi->inodes_per_group) {
        bit_set(b->data, bit);
        grp->free_inodes--;
        if (is_dir) grp->used_dirs++;
        eb_dirty(sbi, b);
        rc = gd_store(sbi, g);
        *out = g * sbi->inodes_per_group + bit + 1;
    }
    eb_put(sbi, b);
out:
    mutex_unlock(&grp->lock);
    return rc;
}

int ext2_alloc_ino(struct ext2_sb_info *sbi, const struct inode *dir, bool is_dir, uint32_t *out) {
    uint32_t g0 = (uint32_t)(dir->ino - 1) / sbi->inodes_per_group;

    if (is_dir && dir->ino == EXT2_ROOT_INO) {              /* top-level directories spread over the groups */
        uint32_t best = 0;

        for (uint32_t g = 0; g < sbi->ngroups; g++)
            if (sbi->grp[g].free_inodes > sbi->grp[best].free_inodes) best = g;
        g0 = best;
    }
    for (int honor = 1; honor >= 0; honor--) {
        for (uint32_t k = 0; k < sbi->ngroups; k++) {
            int rc = take_ino(sbi, (g0 + k) % sbi->ngroups, is_dir, honor, out);

            if (rc != -ENOSPC) return rc;
        }
    }
    return -ENOSPC;
}

void ext2_free_ino(struct ext2_sb_info *sbi, uint32_t ino, bool was_dir) {
    uint32_t g = (ino - 1) / sbi->inodes_per_group, bit = (ino - 1) % sbi->inodes_per_group;
    struct ext2_group *grp = &sbi->grp[g];
    struct ebuf *b;

    if (ino < sbi->first_ino || ino > sbi->inodes_count) { LOG_ERROR("freeing reserved inode %u", ino); return; }
    mutex_lock(&grp->lock);
    b = eb_get(sbi, grp->inode_bitmap);
    if (b) {
        if (!bit_test(b->data, bit)) LOG_ERROR("inode %u freed twice", ino);
        else {
            bit_clear(b->data, bit);
            if (bit < grp->low_i) grp->low_i = bit;
            pend_mark(&grp->pend_i[0], sbi->inodes_per_group, bit, 1);
            grp->free_inodes++;
            if (was_dir && grp->used_dirs) grp->used_dirs--;
            eb_dirty(sbi, b);
            eb_order_weak(sbi, grp->inode_bitmap, ext2_itable_blk(sbi, ino));       /* the inode first, then the bit that frees it */
            gd_store(sbi, g);
        }
        eb_put(sbi, b);
    }
    mutex_unlock(&grp->lock);
}
