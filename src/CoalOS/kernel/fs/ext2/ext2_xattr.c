/**
 * @file ext2_xattr.c
 * @brief Extended attributes of ext2: one attribute block per inode (i_file_acl), loaded with the inode.
 *
 * The VFS keeps the list in memory (xattr.c); this file reads it from the block when the inode is read and writes
 * the whole list back after every change. The block is the standard layout (header, sorted entries, values from the
 * end), so e2fsck and debugfs read it. Blocks are never shared (reference count 1). Namespaces user., trusted. and
 * security.; other entries (ACLs) are not kept.
 */
#define LOG_MODULE "ext2"

#include <kernel/core/log.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/string.h>
#include <kernel/memory/kmalloc.h>
#include "ext2_priv.h"

#define EA_MAGIC     0xEA020000u
#define EA_HDR       32u
#define EA_ENTRY     16u                                 /* fixed part of an entry */
#define EA_PAD(n)    (((n) + 3u) & ~3u)

struct ea_header { uint32_t magic, refcount, blocks, hash, reserved[4]; };
struct ea_entry { uint8_t name_len, name_index; uint16_t value_offs; uint32_t value_block, value_size, hash; };

static const struct { uint8_t index; const char *prefix; } g_ns[] = { { 1, "user." }, { 4, "trusted." }, { 6, "security." } };

static uint32_t entry_hash(const struct ea_entry *e, const uint8_t *name, const uint8_t *value) {
    uint32_t h = 0;

    for (unsigned k = 0; k < e->name_len; k++) h = (h << 5) ^ (h >> 27) ^ name[k];
    if (e->value_block == 0 && e->value_size) {
        const uint32_t *w = (const uint32_t *)value;

        for (uint32_t k = 0; k < EA_PAD(e->value_size) / 4; k++) h = (h << 16) ^ (h >> 16) ^ w[k];
    }
    return h;
}

/* Reads the attribute block into the inode's list. A damaged block is ignored (the attributes read as absent). */
int ext2_xattr_load(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    struct ebuf *b;
    const uint8_t *d;
    uint32_t off = EA_HDR;
    int rc = 0;

    if (!ei->file_acl || !(sbi->sb->flags & SB_XATTR)) return 0;
    b = eb_get(sbi, ei->file_acl);
    if (!b) return 0;
    d = b->data;
    if (((const struct ea_header *)d)->magic != EA_MAGIC) { eb_put(sbi, b); return 0; }
    while (off + EA_ENTRY <= sbi->bs && !rc) {
        const struct ea_entry *e = (const struct ea_entry *)(d + off);
        char name[16 + 256];                             /* the longest prefix ("security.") + 255 + NUL */
        size_t plen = 0;

        if (!e->name_len && !e->name_index && !e->value_offs && !e->value_size) break;      /* the terminator */
        if (off + EA_ENTRY + e->name_len > sbi->bs || e->value_block || e->value_size > sbi->bs || e->value_offs > sbi->bs - e->value_size) break;
        for (unsigned k = 0; k < sizeof(g_ns) / sizeof(g_ns[0]); k++)
            if (g_ns[k].index == e->name_index) { plen = strlen(g_ns[k].prefix); memcpy(name, g_ns[k].prefix, plen); }
        if (plen && plen + e->name_len < sizeof name) {
            memcpy(name + plen, d + off + EA_ENTRY, e->name_len);
            name[plen + e->name_len] = 0;
            rc = xattr_load(i, name, d + e->value_offs, e->value_size);
        }
        off += EA_ENTRY + EA_PAD(e->name_len);
    }
    eb_put(sbi, b);
    return rc;
}

struct pack {
    uint8_t *d;
    uint32_t bs, ent, val;                               /* next entry offset, lowest value offset */
    uint32_t hash;
    int rc;
};

static int pack_one(void *ctx, const char *name, const void *val, size_t len) {
    struct pack *p = ctx;
    struct ea_entry *e;
    size_t plen = 0;
    uint32_t need;

    for (unsigned k = 0; k < sizeof(g_ns) / sizeof(g_ns[0]); k++)
        if (!strncmp(name, g_ns[k].prefix, strlen(g_ns[k].prefix))) {
            e = (struct ea_entry *)(p->d + p->ent);
            plen = strlen(g_ns[k].prefix);
            need = EA_ENTRY + EA_PAD((uint32_t)(strlen(name) - plen)) + EA_PAD((uint32_t)len);
            if (p->ent + need + 4 > p->val) return p->rc = -ENOSPC;        /* entries, a terminator and the values must fit */
            p->val -= EA_PAD((uint32_t)len);
            memcpy(p->d + p->val, val, len);
            e->name_len = (uint8_t)(strlen(name) - plen);
            e->name_index = g_ns[k].index;
            e->value_offs = (uint16_t)p->val;
            e->value_size = (uint32_t)len;
            memcpy(p->d + p->ent + EA_ENTRY, name + plen, e->name_len);
            e->hash = entry_hash(e, (const uint8_t *)name + plen, p->d + p->val);
            p->hash = (p->hash << 16) ^ (p->hash >> 16) ^ e->hash;
            p->ent += EA_ENTRY + EA_PAD(e->name_len);
            return 0;
        }
    return 0;
}

/* Writes the whole list: a block for it if there is anything to keep, none otherwise. */
int ext2_xattr_commit(struct inode *i) {
    struct ext2_inode_info *ei = EI(i);
    struct ext2_sb_info *sbi = ei->sbi;
    struct pack p = { .bs = sbi->bs, .ent = EA_HDR, .val = sbi->bs };
    struct ebuf *b;
    uint32_t blk = ei->file_acl, old = 0;
    uint8_t *tmp = kmalloc(sbi->bs);
    int rc;

    if (!tmp) return -ENOMEM;
    memset(tmp, 0, sbi->bs);
    p.d = tmp;
    rc = xattr_each(i, pack_one, &p);
    if (rc) { kfree(tmp); return rc; }
    if (p.ent == EA_HDR) {                                  /* nothing to keep */
        kfree(tmp);
        if (blk) {
            ei->file_acl = 0;
            ei->i_blocks -= sbi->bs / 512;
            ext2_write_inode(i);
            eb_order_weak(sbi, ext2_bbitmap_blk(sbi, blk), ext2_itable_blk(sbi, (uint32_t)i->ino));
            ext2_free_blocks(sbi, blk, 1);
        }
        return 0;
    }
    if (!blk) {
        rc = ext2_alloc_block(sbi, ei->goal ? ei->goal + 1 : 0, &blk);
        if (rc) { kfree(tmp); return rc; }
        ei->i_blocks += sbi->bs / 512;
        old = 1;
    }
    ((struct ea_header *)tmp)->magic = EA_MAGIC;
    ((struct ea_header *)tmp)->refcount = 1;
    ((struct ea_header *)tmp)->blocks = 1;
    ((struct ea_header *)tmp)->hash = p.hash;
    b = old ? eb_new(sbi, blk) : eb_get(sbi, blk);
    if (!b) { kfree(tmp); return -EIO; }
    memcpy(b->data, tmp, sbi->bs);
    kfree(tmp);
    eb_dirty(sbi, b);
    eb_put(sbi, b);
    if (old) {
        ei->file_acl = blk;
        eb_order(sbi, ext2_itable_blk(sbi, (uint32_t)i->ino), ext2_bbitmap_blk(sbi, blk));  /* the bit before the pointer */
    }
    ext2_write_inode(i);
    eb_order(sbi, ext2_itable_blk(sbi, (uint32_t)i->ino), blk);     /* the content before the pointer */
    return 0;
}
