/**
 * @file buddy.h
 * @brief Physical page allocator (binary buddy system) with two zones.
 *
 * The span from the lowest to the highest usable address is managed in pages; ranges that are not handed
 * in with buddy_add_range() (holes, the kernel image, boot structures) stay reserved. Pages below 4 GiB
 * form the LOW zone (what 32-bit DMA engines can reach, used for all kernel objects); pages above it form
 * the HIGH zone (user data, taken first so the low memory lasts). Everything is reachable through the
 * direct map. Per-page state lives in an array of struct page, so free lists never touch the pages
 * themselves. Blocks are 2^order pages; the allocator remembers each block's order, so freeing needs only
 * the address.
 */
#ifndef BUDDY_H
#define BUDDY_H

#include <kernel/core/types.h>

#define BUDDY_MAX_ORDER 13                  /* largest block: 8192 pages = 32 MiB */

#define BUDDY_REPORT_ORDER 4                /* smallest free block worth telling the host about: 64 KiB */

#define ZONE_LOW    0
#define ZONE_HIGH   1
#define ZONE_COUNT  2

struct page {
    union {
        struct { uint32_t next, prev; };    /* free: free-list links (page indexes) */
        uint32_t ptmap[2];                  /* a user page table (paging.c): bit g is set if entries 8g..8g+7 may be non-zero */
    };
    uint16_t refcount;                      /* frame.c: references by page-table entries */
    uint8_t  meta;                          /* free/allocated flag and block order */
#ifdef COAL_DEBUG_KERNEL
    uint8_t  dbg;                           /* freed and filled with 0x6b since it was last handed out */
#endif
};

/** Bytes of struct page needed to manage a region of the given size. */
static inline size_t buddy_meta_bytes(size_t region_bytes) {
    return (region_bytes >> 12) * sizeof(struct page);
}

/** Manage the span [base, end). `pages` must hold buddy_meta_bytes(end - base) bytes. Every page starts
 *  reserved: hand out memory with buddy_add_range(). */
void buddy_init(uintptr_t base, uintptr_t end, struct page *pages);

/** Make [start, end) (page aligned, inside the span) available for allocation. */
void buddy_add_range(uintptr_t start, uintptr_t end);

/** Allocate 2^order contiguous pages from the LOW zone. Returns the physical address or 0. */
uintptr_t buddy_alloc_pages(unsigned order);

/** Allocate one page, preferring the HIGH zone. */
uintptr_t buddy_alloc_page_user(void);

/** Free a block returned by one of the allocators. Panics on an invalid or double free. */
void buddy_free_pages(uintptr_t phys);

#ifdef COAL_DEBUG_KERNEL
/** Order of the allocated block starting at phys, or -1 if phys is not the head of one. */
int buddy_order_of(uintptr_t phys);
#endif

#define META_RESERVED 0x20u                 /* struct page.meta: not managed (holes, the kernel image, boot structures) */

extern struct page *g_buddy_pages;          /* buddy.c: one per page of the span */
extern uintptr_t g_buddy_base;
extern size_t g_buddy_count;

/** Page descriptor for a managed (not reserved) address, or NULL. Inline: every page-table entry copied or dropped asks. */
static inline struct page *buddy_page(uintptr_t phys) {
    if (phys < g_buddy_base || phys - g_buddy_base >= ((uintptr_t)g_buddy_count << 12))
        return NULL;
    struct page *pg = &g_buddy_pages[(phys - g_buddy_base) >> 12];
    return (pg->meta & META_RESERVED) ? NULL : pg;
}

/* Giving free memory back to the host (virtio_balloon.c). A free block is warm until the host has been told about it; a block that
 * merges with a warm one is warm again. What a cold page holds is undefined, as for every free page. */

/** Free pages in warm blocks of BUDDY_REPORT_ORDER and larger. One word, read without the lock. */
size_t buddy_warm_pages(void);

/** Takes up to `max` warm blocks of together at most `max_pages` off the free lists, the largest first, and leaves an eighth of
 *  each zone. The caller owns them until buddy_report_done(). Returns how many. */
unsigned buddy_report_take(uintptr_t *phys, unsigned max, size_t max_pages);

/** Size of a block from buddy_report_take(). */
size_t buddy_block_bytes(uintptr_t phys);

/** Puts such a block back, as cold if the host has taken its pages. */
void buddy_report_done(uintptr_t phys, bool cold);

size_t buddy_total_pages(unsigned zone);
size_t buddy_free_pages_count(unsigned zone);

#endif /* BUDDY_H */
