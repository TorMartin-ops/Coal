/**
 * @file page_cache.h
 * @brief Cache of 4 KiB file pages, keyed by (owner, key, page index).
 *
 * The owner is the file system instance and the key names a file inside it
 * (FAT: the first cluster). The cache only stores pages; the file system does
 * the I/O, under its own lock: it fills new pages, writes back dirty ones
 * (pc_first_dirty) and drops the pages of files that disappear. Clean, unpinned
 * pages are evicted in LRU order when low memory runs short (reclaim.h); dirty
 * pages never are. The cache has no other limit.
 */
#ifndef PAGE_CACHE_H
#define PAGE_CACHE_H

#include <kernel/core/types.h>

#define PC_PAGE_SIZE 4096u

typedef struct pc_page {
    uint8_t  *data;                 /* PC_PAGE_SIZE bytes */
    const void *owner;
    uint32_t key, idx;
    uint32_t pins;
    uint64_t used;                  /* stamp of when it was let go last (reclaim.h) */
    bool     dirty, on_lru;
    struct pc_page *hnext;          /* hash chain */
    struct pc_page *lprev, *lnext;  /* LRU of the pages that can be dropped, most recent first */
    struct pc_page *dprev, *dnext;  /* dirty list, oldest first */
} pc_page_t;

/** The page, pinned and made most recent, or NULL. */
pc_page_t *pc_find(const void *owner, uint32_t key, uint32_t idx);

/** A new pinned page with undefined contents; the caller has checked that it is not cached. NULL if out of memory. */
pc_page_t *pc_add(const void *owner, uint32_t key, uint32_t idx);

void pc_put(pc_page_t *p);
void pc_mark_dirty(pc_page_t *p);
void pc_mark_clean(pc_page_t *p);

/** Removes unpinned pages idx in [from, to) of a file without writing them back. */
void pc_drop(const void *owner, uint32_t key, uint32_t from, uint32_t to);

/** Removes every unpinned page of the owner (unmount). */
void pc_drop_owner(const void *owner);

/** Oldest dirty page of the owner, pinned; NULL when none. */
pc_page_t *pc_first_dirty(const void *owner);

/** True when so many pages are dirty that writing them out should start now, or (hard) that the writer should wait for it. */
bool pc_too_dirty(bool hard);
size_t pc_dirty_count(void);

/** Boot: from now on the cache gives memory back when it is asked to. */
void pc_init(void);

#endif
