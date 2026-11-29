/**
 * @file ext2_alloc.c
 * @brief Block and inode allocation: the bitmaps of the block groups and the free counts that go with them.
 *
 * Each group has a mutex over its two bitmaps and its counters; only one group lock is held at a time, so
 * allocations in different groups run in parallel. The counters live in memory and are copied into the group
 * descriptor block (dirtying it) on every change; the superblock totals are summed when the volume is flushed.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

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

/* First clear bit in [from, to), or `to`. */
static uint32_t find_zero(const uint8_t *bm, uint32_t from, uint32_t to) {
    for (uint32_t i = from; i < to; ) {
        if ((i & 7) == 0 && bm[i >> 3] == 0xFF) { i += 8; continue; }
        if (!bit_test(bm, i)) return i;
        i++;
    }
    return to;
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
static int take_block(struct ext2_sb_info *sbi, uint32_t g, uint32_t want, uint32_t *out) {
    struct ext2_group *grp = &sbi->grp[g];
    struct ebuf *b;
    uint32_t bit;
    int rc = -ENOSPC;

    mutex_lock(&grp->lock);
    if (grp->free_blocks == 0) goto out;
    b = eb_get(sbi, grp->block_bitmap);
    if (!b) { rc = -EIO; goto out; }
    bit = find_zero(b->data, want, grp->nblocks);
    if (bit == grp->nblocks && want) {                      /* nothing behind the goal: look in front of it */
        bit = find_zero(b->data, 0, want);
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

    if (!fs_is_root() && ext2_free_blocks_total(sbi) <= sbi->r_blocks) return -ENOSPC;
    if (goal < sbi->first_data_block || goal >= sbi->blocks_count) goal = sbi->first_data_block;
    g0 = (goal - sbi->first_data_block) / sbi->blocks_per_group;
    want = goal - sbi->grp[g0].first_block;
    for (uint32_t k = 0; k < sbi->ngroups; k++) {
        int rc = take_block(sbi, (g0 + k) % sbi->ngroups, k ? 0 : want, out);

        if (rc != -ENOSPC) return rc;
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
        eb_dirty(sbi, b);
        eb_put(sbi, b);
        gd_store(sbi, g);
        mutex_unlock(&grp->lock);
        start += run;
        n -= run;
    }
}

/* Takes one inode number of group g. */
static int take_ino(struct ext2_sb_info *sbi, uint32_t g, bool is_dir, uint32_t *out) {
    struct ext2_group *grp = &sbi->grp[g];
    struct ebuf *b;
    uint32_t from = g == 0 ? sbi->first_ino - 1 : 0, bit;
    int rc = -ENOSPC;

    mutex_lock(&grp->lock);
    if (grp->free_inodes == 0) goto out;
    b = eb_get(sbi, grp->inode_bitmap);
    if (!b) { rc = -EIO; goto out; }
    bit = find_zero(b->data, from, sbi->inodes_per_group);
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
    for (uint32_t k = 0; k < sbi->ngroups; k++) {
        int rc = take_ino(sbi, (g0 + k) % sbi->ngroups, is_dir, out);

        if (rc != -ENOSPC) return rc;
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
            grp->free_inodes++;
            if (was_dir && grp->used_dirs) grp->used_dirs--;
            eb_dirty(sbi, b);
            gd_store(sbi, g);
        }
        eb_put(sbi, b);
    }
    mutex_unlock(&grp->lock);
}
