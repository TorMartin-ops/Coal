/**
 * @file ext2_dir.c
 * @brief ext2 directories: linear lists of variable-length entries in the blocks of the directory.
 *
 * Callers hold the directory's inode mutex. Directory blocks are metadata: they live in the block cache and reach
 * the disk after the inode and bitmaps that a new entry depends on. An entry is removed by merging it into its
 * predecessor, or by clearing its inode number when it starts a block. Hashed (indexed) directories written by
 * other systems are read as plain lists; changing one drops its index flag, which fsck rebuilds.
 */
#define LOG_MODULE "ext2"
#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include "ext2_priv.h"

uint8_t ext2_ft_of(uint32_t mode) {
    switch (mode & S_IFMT) {
    case S_IFREG:  return EXT2_FT_REG;
    case S_IFDIR:  return EXT2_FT_DIR;
    case S_IFCHR:  return EXT2_FT_CHR;
    case S_IFBLK:  return EXT2_FT_BLK;
    case S_IFIFO:  return EXT2_FT_FIFO;
    case S_IFSOCK: return EXT2_FT_SOCK;
    case S_IFLNK:  return EXT2_FT_SYMLINK;
    default:       return EXT2_FT_UNKNOWN;
    }
}

static uint8_t dt_of(uint8_t ft) {
    switch (ft) {
    case EXT2_FT_REG:     return DT_REG;
    case EXT2_FT_DIR:     return DT_DIR;
    case EXT2_FT_CHR:     return DT_CHR;
    case EXT2_FT_BLK:     return DT_BLK;
    case EXT2_FT_FIFO:    return DT_FIFO;
    case EXT2_FT_SOCK:    return DT_SOCK;
    case EXT2_FT_SYMLINK: return DT_LNK;
    default:              return DT_UNKNOWN;
    }
}

static struct ebuf *dir_block(struct inode *dir, uint32_t lblk) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    uint32_t pb;

    if (ext2_bmap(dir, lblk, false, &pb) || !pb) {
        LOG_ERROR("directory %u has no block %u", (unsigned)dir->ino, lblk);
        return NULL;
    }
    return eb_get(sbi, pb);
}

/* An entry that stays inside the block and is big enough for its name; otherwise the directory is damaged. */
static bool entry_ok(const struct ext2_sb_info *sbi, const struct ext2_dirent *de, uint32_t pos) {
    return de->rec_len >= EXT2_DIR_REC_LEN(1) && !(de->rec_len & 3) && pos + de->rec_len <= sbi->bs &&
           de->rec_len >= EXT2_DIR_REC_LEN(de->name_len);
}

static uint32_t dir_blocks(const struct ext2_sb_info *sbi, const struct inode *dir) { return (uint32_t)(dir->size / sbi->bs); }

/* Finds the entry for name: *bp the referenced block, *de the entry, *prev the one before it in the block (or NULL). */
static int find_entry(struct inode *dir, const char *name, size_t len, struct ebuf **bp, struct ext2_dirent **de, struct ext2_dirent **prev) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;

    for (uint32_t lb = 0; lb < dir_blocks(sbi, dir); lb++) {
        struct ebuf *b = dir_block(dir, lb);
        struct ext2_dirent *p = NULL;

        if (!b) return -EIO;
        for (uint32_t pos = 0; pos < sbi->bs; ) {
            struct ext2_dirent *e = (struct ext2_dirent *)(b->data + pos);

            if (!entry_ok(sbi, e, pos)) { eb_put(sbi, b); LOG_ERROR("directory %u is corrupt", (unsigned)dir->ino); return -EIO; }
            if (e->inode && e->name_len == len && !memcmp(e->name, name, len)) {
                *bp = b;
                *de = e;
                if (prev) *prev = p;
                return 0;
            }
            p = e;
            pos += e->rec_len;
        }
        eb_put(sbi, b);
    }
    return -ENOENT;
}

int ext2_dir_lookup(struct inode *dir, const char *name, size_t len, uint32_t *ino) {
    struct ebuf *b;
    struct ext2_dirent *de;
    int rc = find_entry(dir, name, len, &b, &de, NULL);

    if (rc) return rc;
    *ino = de->inode;
    eb_put(EI(dir)->sbi, b);
    return 0;
}

static void fill_entry(struct ext2_sb_info *sbi, struct ext2_dirent *de, const char *name, size_t len, uint32_t ino, uint32_t mode) {
    de->inode = ino;
    de->name_len = (uint8_t)len;
    de->file_type = (sbi->incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) ? ext2_ft_of(mode) : 0;
    memcpy(de->name, name, len);
}

static void drop_index(struct inode *dir) {
    if (EI(dir)->flags & EXT2_INDEX_FL) { EI(dir)->flags &= ~EXT2_INDEX_FL; ext2_write_inode(dir); }
}

int ext2_dir_add(struct inode *dir, const char *name, size_t len, uint32_t ino, uint32_t mode) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    uint32_t need = EXT2_DIR_REC_LEN(len), nb = dir_blocks(sbi, dir), pb;
    struct ebuf *b;
    int rc;

    if (len == 0 || len > EXT2_NAME_LEN) return -ENAMETOOLONG;
    for (uint32_t lb = 0; lb < nb; lb++) {
        b = dir_block(dir, lb);
        if (!b) return -EIO;
        for (uint32_t pos = 0; pos < sbi->bs; ) {
            struct ext2_dirent *e = (struct ext2_dirent *)(b->data + pos), *n;
            uint32_t real;

            if (!entry_ok(sbi, e, pos)) { eb_put(sbi, b); return -EIO; }
            real = e->inode ? EXT2_DIR_REC_LEN(e->name_len) : 0;
            if (e->rec_len - real >= need) {
                if (real) {                                 /* split off the slack behind a live entry */
                    n = (struct ext2_dirent *)((uint8_t *)e + real);
                    n->rec_len = (uint16_t)(e->rec_len - real);
                    e->rec_len = (uint16_t)real;
                    e = n;
                }
                fill_entry(sbi, e, name, len, ino, mode);
                eb_dirty(sbi, b);
                eb_order(sbi, b->blk, ext2_itable_blk(sbi, ino));                       /* the inode before the name */
                eb_put(sbi, b);
                drop_index(dir);
                return 0;
            }
            pos += e->rec_len;
        }
        eb_put(sbi, b);
    }
    rc = ext2_bmap(dir, nb, true, &pb);                      /* no room: the directory grows by a block */
    if (rc) return rc;
    b = eb_new(sbi, pb);
    if (!b) return -EIO;
    ((struct ext2_dirent *)b->data)->rec_len = (uint16_t)sbi->bs;
    rc = eb_first(sbi, b, EB_FIRST_DIR);                    /* the empty block is on the disk before the inode that points at it */
    if (rc) { eb_put(sbi, b); return rc; }
    fill_entry(sbi, (struct ext2_dirent *)b->data, name, len, ino, mode);
    eb_dirty(sbi, b);
    eb_order(sbi, pb, ext2_itable_blk(sbi, ino));
    eb_put(sbi, b);
    dir->size += sbi->bs;
    drop_index(dir);
    return ext2_write_inode(dir);
}

int ext2_dir_remove(struct inode *dir, const char *name, size_t len, bool moved) {
    struct ebuf *b;
    struct ext2_dirent *de, *prev;
    int rc = find_entry(dir, name, len, &b, &de, &prev);
    uint32_t ino;

    if (rc) return rc;
    ino = de->inode;
    if (prev) prev->rec_len = (uint16_t)(prev->rec_len + de->rec_len);
    else de->inode = 0;
    eb_dirty(EI(dir)->sbi, b);
    /* The name goes before its inode dies. A rename has asked for the opposite, the inode before its new name, and both
     * names are often in one block: a cycle, whose wrong half could win. */
    if (!moved) eb_order(EI(dir)->sbi, ext2_itable_blk(EI(dir)->sbi, ino), b->blk);
    eb_put(EI(dir)->sbi, b);
    drop_index(dir);
    return 0;
}

int ext2_dir_blk(struct inode *dir, const char *name, size_t len, uint32_t *blk) {
    struct ebuf *b;
    struct ext2_dirent *de;
    int rc = find_entry(dir, name, len, &b, &de, NULL);

    if (rc) return rc;
    *blk = b->blk;
    eb_put(EI(dir)->sbi, b);
    return 0;
}

int ext2_dir_retarget(struct inode *dir, const char *name, size_t len, uint32_t ino, uint32_t mode) {
    struct ebuf *b;
    struct ext2_dirent *de;
    int rc = find_entry(dir, name, len, &b, &de, NULL);

    if (rc) return rc;
    de->inode = ino;
    if (EI(dir)->sbi->incompat & EXT2_FEATURE_INCOMPAT_FILETYPE) de->file_type = ext2_ft_of(mode);
    eb_dirty(EI(dir)->sbi, b);
    /* The entry let go of a file for this inode: when other names tie the two blocks into a cycle (one removed whose inode is
     * in the same block of the table), this order is not the one to give up. */
    eb_order_keep(EI(dir)->sbi, b->blk, ext2_itable_blk(EI(dir)->sbi, ino));
    eb_put(EI(dir)->sbi, b);
    return 0;
}

int ext2_dir_empty(struct inode *dir) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;

    for (uint32_t lb = 0; lb < dir_blocks(sbi, dir); lb++) {
        struct ebuf *b = dir_block(dir, lb);

        if (!b) return -EIO;
        for (uint32_t pos = 0; pos < sbi->bs; ) {
            struct ext2_dirent *e = (struct ext2_dirent *)(b->data + pos);

            if (!entry_ok(sbi, e, pos)) { eb_put(sbi, b); return -EIO; }
            if (e->inode && !(e->name_len == 1 && e->name[0] == '.') && !(e->name_len == 2 && e->name[0] == '.' && e->name[1] == '.')) {
                eb_put(sbi, b);
                return -ENOTEMPTY;
            }
            pos += e->rec_len;
        }
        eb_put(sbi, b);
    }
    return 0;
}

int ext2_dir_init(struct inode *dir, uint32_t parent_ino) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    struct ext2_dirent *dot, *dotdot;
    uint32_t pb;
    struct ebuf *b;
    int rc = ext2_bmap(dir, 0, true, &pb);

    if (rc) return rc;
    b = eb_new(sbi, pb);
    if (!b) return -EIO;
    dot = (struct ext2_dirent *)b->data;
    fill_entry(sbi, dot, ".", 1, (uint32_t)dir->ino, S_IFDIR);
    dot->rec_len = EXT2_DIR_REC_LEN(1);
    dotdot = (struct ext2_dirent *)(b->data + dot->rec_len);
    fill_entry(sbi, dotdot, "..", 2, parent_ino, S_IFDIR);
    dotdot->rec_len = (uint16_t)(sbi->bs - dot->rec_len);
    rc = eb_first(sbi, b, EB_FIRST_DOTS);                   /* the block is on the disk before the inode that points at it */
    eb_put(sbi, b);
    if (rc) return rc;
    dir->size = sbi->bs;
    return ext2_write_inode(dir);
}

int ext2_dir_set_parent(struct inode *dir, uint32_t parent_ino) {
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    struct ebuf *b = dir_block(dir, 0);
    struct ext2_dirent *e;

    if (!b) return -EIO;
    e = (struct ext2_dirent *)b->data;
    if (!entry_ok(sbi, e, 0) || e->rec_len + EXT2_DIR_REC_LEN(2) > sbi->bs) { eb_put(sbi, b); return -EIO; }
    e = (struct ext2_dirent *)(b->data + e->rec_len);
    if (e->name_len != 2 || e->name[0] != '.' || e->name[1] != '.') { eb_put(sbi, b); return -EIO; }
    e->inode = parent_ino;
    eb_dirty(sbi, b);
    eb_put(sbi, b);
    return 0;
}

/* getdents: *pos is a byte offset into the directory; entries removed or merged since the last call are skipped
 * by resynchronising from the start of the block. */
int ext2_readdir(vnode_t *v, off_t *pos, struct vfs_dirent *out) {
    struct inode *dir = v->inode;
    struct ext2_sb_info *sbi = EI(dir)->sbi;
    uint64_t p = (uint64_t)*pos;
    int rc = 0;

    mutex_lock(&dir->lock);
    while (rc == 0 && p < (uint64_t)dir->size) {
        uint32_t lb = (uint32_t)(p / sbi->bs), want = (uint32_t)(p % sbi->bs);
        struct ebuf *b = dir_block(dir, lb);
        bool found = false;

        if (!b) { rc = -EIO; break; }
        for (uint32_t pos_in = 0; pos_in < sbi->bs; ) {
            struct ext2_dirent *e = (struct ext2_dirent *)(b->data + pos_in);

            if (!entry_ok(sbi, e, pos_in)) { rc = -EIO; break; }
            if (pos_in >= want && e->inode) {
                memcpy(out->name, e->name, e->name_len);
                out->name[e->name_len] = '\0';
                out->ino = e->inode;
                out->type = dt_of(e->file_type);
                *pos = (off_t)((uint64_t)lb * sbi->bs + pos_in + e->rec_len);
                found = true;
                break;
            }
            pos_in += e->rec_len;
        }
        eb_put(sbi, b);
        if (found) { rc = 1; break; }
        p = ((uint64_t)lb + 1) * sbi->bs;
    }
    mutex_unlock(&dir->lock);
    return rc;
}
