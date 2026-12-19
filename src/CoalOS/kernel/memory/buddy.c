/**
 * @file buddy.c
 * @brief Binary buddy page allocator with a LOW (below 4 GiB) and a HIGH zone.
 *
 * Free blocks sit on doubly linked lists threaded through struct page by page
 * index, so removing a buddy while merging is O(1). A block never merges across the zone boundary
 * (4 GiB is aligned to the largest block) or over reserved pages.
 */

#include <kernel/memory/buddy.h>
#include <kernel/memory/paging.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/assert.h>
#include <kernel/lib/string.h>
#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/ksan.h>
#endif
#include <kernel/debug/racecheck.h>

#define META_FREE  0x80u
#define META_ALLOC 0x40u
#define META_ORDER 0x1Fu
#define NONE       0xFFFFFFFFu

static uint32_t g_free[ZONE_COUNT][BUDDY_MAX_ORDER + 1];
struct page *g_buddy_pages;
uintptr_t g_buddy_base;
size_t g_buddy_count;                  /* pages in the span */
static size_t g_zone_pages[ZONE_COUNT];
static size_t g_zone_free[ZONE_COUNT];
static spinlock_t g_lock;

/* Hot pages: up to HOT_MAX single pages per zone that were freed and not merged, handed out first by the next single-page
 * allocations. A fork or exit frees and allocates page tables, stacks and data pages one at a time; without this list every
 * free merges a page up through the orders and the next allocation splits it down again. Hot pages count as free, have
 * meta 0 (a second free of one is caught as a double free) and are linked through next. They are merged when a larger
 * block cannot be found otherwise. */
#define HOT_MAX 64
static uint32_t g_hot[ZONE_COUNT];
static unsigned g_hot_n[ZONE_COUNT];

static inline unsigned zone_of(size_t idx) { return g_buddy_base + ((uintptr_t)idx << PAGE_SHIFT) >= ZONE_HIGH_START_PHYS ? ZONE_HIGH : ZONE_LOW; }

static void push_free(size_t idx, unsigned order) {
    uint32_t *head = &g_free[zone_of(idx)][order];
    g_buddy_pages[idx].prev = NONE;
    g_buddy_pages[idx].next = *head;
    if (*head != NONE)
        g_buddy_pages[*head].prev = idx;
    *head = idx;
    g_buddy_pages[idx].meta = META_FREE | order;
}

static void unlink_free(size_t idx, unsigned order) {
    struct page *p = &g_buddy_pages[idx];
    if (p->prev != NONE)
        g_buddy_pages[p->prev].next = p->next;
    else
        g_free[zone_of(idx)][order] = p->next;
    if (p->next != NONE)
        g_buddy_pages[p->next].prev = p->prev;
    p->meta = 0;
}

void buddy_init(uintptr_t base, uintptr_t end, struct page *pages) {
    base = PAGE_ALIGN_DOWN(base);
    end = PAGE_ALIGN_UP(end);
    if (end <= base)
        KERNEL_PANIC_HALT("buddy_init: empty region");
    spinlock_init(&g_lock);
    g_buddy_pages = pages;
    g_buddy_base = base;
    g_buddy_count = (end - base) >> PAGE_SHIFT;
    /* Every page starts reserved: a byte fill makes meta META_RESERVED (and the other fields of a reserved page are never read),
     * as one string store instead of a loop over the array. buddy_add_range() sets up the pages it hands in. */
    memset(pages, META_RESERVED, g_buddy_count * sizeof(struct page));
    for (unsigned z = 0; z < ZONE_COUNT; z++)
        for (unsigned o = 0; o <= BUDDY_MAX_ORDER; o++)
            g_free[z][o] = NONE;
}

void buddy_add_range(uintptr_t start, uintptr_t end) {
    size_t idx = (PAGE_ALIGN_UP(start) - g_buddy_base) >> PAGE_SHIFT;
    size_t stop = (PAGE_ALIGN_DOWN(end) - g_buddy_base) >> PAGE_SHIFT;

    if (stop > g_buddy_count || start < g_buddy_base)
        KERNEL_PANIC_HALT("buddy_add_range: outside the managed span");
    if (stop > idx)                     /* managed, unreferenced, not a block head: all fields zero */
        memset(&g_buddy_pages[idx], 0, (stop - idx) * sizeof(struct page));
    while (idx < stop) {                /* carve the largest naturally aligned blocks */
        unsigned order = BUDDY_MAX_ORDER;
        while (order > 0 && ((idx & (((size_t)1 << order) - 1)) || idx + ((size_t)1 << order) > stop))
            order--;
        push_free(idx, order);
        g_zone_free[zone_of(idx)] += (size_t)1 << order;
        g_zone_pages[zone_of(idx)] += (size_t)1 << order;
        idx += (size_t)1 << order;
    }
}

#ifdef COAL_DEBUG_KERNEL
/* Debug kernel: a freed block is filled with 0x6b and every page remembers it; the fill is checked when the page
 * is handed out again, so a write through a stale pointer shows up. Pages never freed before carry no fill. */
#define DBG_POISON 0x6b

static void poison_pages(size_t idx, unsigned order) {
    uintptr_t lo = g_buddy_base + ((uintptr_t)idx << PAGE_SHIFT), cr3;
    asm volatile("mov %%cr3, %0" : "=r"(cr3));
    cr3 &= ~(uintptr_t)(PAGE_SIZE - 1);
    if (cr3 >= lo && cr3 < lo + (PAGE_SIZE << order))
        ksan_report(KSAN_MEM, "freeing page %#lx, the page directory loaded in CR3", (unsigned long)lo);
    memset(phys_to_virt(g_buddy_base + ((uintptr_t)idx << PAGE_SHIFT)), DBG_POISON, PAGE_SIZE << order);
    racecheck_forget(phys_to_virt(g_buddy_base + ((uintptr_t)idx << PAGE_SHIFT)), PAGE_SIZE << order);     /* the race checker's inventory: a new life */
    for (size_t i = 0; i < ((size_t)1 << order); i++)
        g_buddy_pages[idx + i].dbg = 1;
}

static void check_pages(size_t idx, unsigned order) {
    for (size_t i = 0; i < ((size_t)1 << order); i++) {
        struct page *pg = &g_buddy_pages[idx + i];
        if (!pg->dbg)
            continue;
        pg->dbg = 0;
        const uint8_t *p = phys_to_virt(g_buddy_base + ((uintptr_t)(idx + i) << PAGE_SHIFT));
        size_t off = memspan(p, DBG_POISON, PAGE_SIZE);     /* a byte loop made each allocation of pages cost ms */
        if (off < PAGE_SIZE)
            ksan_report(KSAN_MEM, "freed page %#lx was written after it was freed (first byte at offset %lu, value %#x)",
                        (unsigned long)(g_buddy_base + ((uintptr_t)(idx + i) << PAGE_SHIFT)), (unsigned long)off, p[off]);
    }
}

int buddy_order_of(uintptr_t phys) {
    struct page *pg = buddy_page(phys);
    return pg && (pg->meta & META_ALLOC) && !(phys & (PAGE_SIZE - 1)) ? (int)(pg->meta & META_ORDER) : -1;
}
#endif

/* Take a block of 2^order pages from the given zone; (size_t)-1 if it has none. */
static size_t take(unsigned zone, unsigned order) {
    if (order == 0 && g_hot_n[zone]) {
        size_t idx = g_hot[zone];
        g_hot[zone] = g_buddy_pages[idx].next;
        g_hot_n[zone]--;
        g_buddy_pages[idx].meta = META_ALLOC;
        g_zone_free[zone]--;
        return idx;
    }
    unsigned o = order;
    while (o <= BUDDY_MAX_ORDER && g_free[zone][o] == NONE)
        o++;
    if (o > BUDDY_MAX_ORDER)
        return (size_t)-1;

    size_t idx = g_free[zone][o];
    unlink_free(idx, o);
    while (o > order) {                 /* split, returning the upper halves */
        o--;
        push_free(idx + ((size_t)1 << o), o);
    }
    g_buddy_pages[idx].meta = META_ALLOC | order;
    g_zone_free[zone] -= (size_t)1 << order;
    return idx;
}

/* Puts the free block idx of `order` on the free lists, merged with its buddies while they are free. g_lock held. */
static void merge_free(size_t idx, unsigned order, unsigned zone) {
    while (order < BUDDY_MAX_ORDER) {   /* merge with the buddy while it is free */
        size_t buddy = idx ^ ((size_t)1 << order);
        if (buddy >= g_buddy_count || zone_of(buddy) != zone || g_buddy_pages[buddy].meta != (META_FREE | order))
            break;
        unlink_free(buddy, order);
        if (buddy < idx)
            idx = buddy;
        order++;
    }
    push_free(idx, order);
}

/* Merges every hot page of every zone; true if there was one. g_lock held. */
static bool drain_hot(void) {
    bool any = false;
    for (unsigned z = 0; z < ZONE_COUNT; z++) {
        while (g_hot_n[z]) {
            size_t idx = g_hot[z];
            g_hot[z] = g_buddy_pages[idx].next;
            g_hot_n[z]--;
            merge_free(idx, 0, z);
            any = true;
        }
    }
    return any;
}

static uintptr_t alloc(unsigned order, bool high_ok) {
    if (order > BUDDY_MAX_ORDER)
        return 0;
    uintptr_t flags = spinlock_acquire_irqsave(&g_lock);
    size_t idx;
    do {
        idx = high_ok && g_zone_free[ZONE_HIGH] ? take(ZONE_HIGH, order) : (size_t)-1;   /* no scan of an empty zone */
        if (idx == (size_t)-1)
            idx = take(ZONE_LOW, order);
    } while (idx == (size_t)-1 && order && drain_hot());
    spinlock_release_irqrestore(&g_lock, flags);
#ifdef COAL_DEBUG_KERNEL
    if (idx != (size_t)-1)
        check_pages(idx, order);
#endif
    return idx == (size_t)-1 ? 0 : g_buddy_base + ((uintptr_t)idx << PAGE_SHIFT);
}

uintptr_t buddy_alloc_pages(unsigned order) { return alloc(order, false); }
uintptr_t buddy_alloc_page_user(void) { return alloc(0, true); }

void buddy_free_pages(uintptr_t phys) {
    struct page *pg = buddy_page(phys);
    if (!pg || (phys & (PAGE_SIZE - 1)))
        KERNEL_PANIC_HALT("buddy_free_pages: address not managed");
    size_t idx = (size_t)(pg - g_buddy_pages);

    uintptr_t flags = spinlock_acquire_irqsave(&g_lock);
    if (!(pg->meta & META_ALLOC))
        KERNEL_PANIC_HALT("buddy_free_pages: double free or not a block head");

    unsigned zone = zone_of(idx), order = pg->meta & META_ORDER;
#ifdef COAL_DEBUG_KERNEL
    poison_pages(idx, order);
#endif
    pg->meta = 0;
    g_zone_free[zone] += (size_t)1 << order;
    if (order == 0 && g_hot_n[zone] < HOT_MAX) {
        pg->next = g_hot[zone];
        g_hot[zone] = (uint32_t)idx;
        g_hot_n[zone]++;
    } else {
        merge_free(idx, order, zone);
    }
    spinlock_release_irqrestore(&g_lock, flags);
}

size_t buddy_total_pages(unsigned zone) { return g_zone_pages[zone]; }
/* Read without the lock: one word, for decisions that tolerate a count that is one allocation old (refill the zero pool, call
 * the OOM killer, /proc/meminfo). */
size_t buddy_free_pages_count(unsigned zone) { return RACE_BENIGN(g_zone_free[zone]); }
