/**
 * @file frame.c
 * @brief Reference counts on top of the buddy allocator's single pages.
 */

#include <kernel/memory/frame.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/reclaim.h>
#include <kernel/sync/spinlock.h>
#include <kernel/lib/string.h>
#include <kernel/lib/assert.h>
#include <kernel/debug/racecheck.h>
#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/ksan.h>
#define LOG_MODULE "frame"
#include <kernel/core/log.h>
#endif

/* Zero-filled frames prepared while the CPU is idle, so that a fault or a new
 * page table does not have to clear 4 KiB itself. They still count as free
 * memory and give way to ordinary allocations when the buddy allocator is empty. */
#define ZERO_POOL      32
#define POOL_RESERVE   256              /* pages the buddy allocator keeps before refilling */

static uintptr_t g_pool[ZERO_POOL];
static volatile unsigned g_pool_n;
static size_t g_pool_zone[ZONE_COUNT];
static spinlock_t g_pool_lock;

static inline unsigned zone_of_phys(uintptr_t phys) { return phys >= ZONE_HIGH_START_PHYS ? ZONE_HIGH : ZONE_LOW; }

/* Take a pool frame; only a lowmem one if `low` (page tables must be reachable). */
static uintptr_t pool_pop(bool low) {
    uintptr_t phys = 0;
    if (!RACE_BENIGN(g_pool_n))
        return 0;                       /* the common case when busy: no lock (a look; the count is read again under it) */
    uintptr_t flags = spinlock_acquire_irqsave(&g_pool_lock);
    if (g_pool_n && (!low || g_pool[g_pool_n - 1] < ZONE_HIGH_START_PHYS)) {
        phys = g_pool[--g_pool_n];
        g_pool_zone[zone_of_phys(phys)]--;
    }
    spinlock_release_irqrestore(&g_pool_lock, flags);
    return phys;
}

static void clear_frame(uintptr_t phys) {
    memset(phys_to_virt(phys), 0, PAGE_SIZE);
}

bool frame_refill_zeroed(void) {
    if (RACE_BENIGN(g_pool_n) >= ZERO_POOL || buddy_free_pages_count(ZONE_LOW) + buddy_free_pages_count(ZONE_HIGH) < POOL_RESERVE)
        return false;                   /* a look without the lock; the frame is only kept if there is room under it */
    uintptr_t phys = buddy_alloc_page_user();
    if (!phys)
        return false;
    clear_frame(phys);

    uintptr_t flags = spinlock_acquire_irqsave(&g_pool_lock);
    bool kept = g_pool_n < ZERO_POOL;
    if (kept) {
        g_pool[g_pool_n++] = phys;
        g_pool_zone[zone_of_phys(phys)]++;
    }
    spinlock_release_irqrestore(&g_pool_lock, flags);
    if (!kept)
        buddy_free_pages(phys);
    return true;
}

size_t frame_pool_pages(unsigned zone) { return g_pool_zone[zone]; }

#ifdef COAL_DEBUG_KERNEL
/* Debug kernel: who allocated each frame and who dropped the last two references, so that a put on a frame that
 * holds no reference reports both histories instead of just panicking. */
#define FT_PAGES (1u << 17)
#define FT_DEPTH 7
struct ftrack {
    uintptr_t alloc[FT_DEPTH], put[2][FT_DEPTH];
    uint8_t n_alloc, n_put[2];
    uint16_t old_put[2];
};
static struct ftrack g_ft[FT_PAGES];

/* The history is a diagnostic kept without a lock (two tasks that drop references to one shared frame can interleave their
 * entries): the race checker does not look at it. */
static void ft_alloc(uintptr_t phys) {
    uintptr_t i = phys >> 12;

    if (i < FT_PAGES) {
        racecheck_off();
        g_ft[i].n_alloc = (uint8_t)ksan_capture(g_ft[i].alloc, FT_DEPTH);
        g_ft[i].n_put[0] = g_ft[i].n_put[1] = 0;
        racecheck_on();
    }
}

static void ft_put(uintptr_t phys, uint16_t old) {
    uintptr_t i = phys >> 12;

    if (i < FT_PAGES) {
        struct ftrack *t = &g_ft[i];

        racecheck_off();
        memcpy(t->put[1], t->put[0], sizeof t->put[0]);
        t->n_put[1] = t->n_put[0];
        t->old_put[1] = t->old_put[0];
        t->n_put[0] = (uint8_t)ksan_capture(t->put[0], FT_DEPTH);
        t->old_put[0] = old;
        racecheck_on();
    }
}

static void ft_report(uintptr_t phys) {
    uintptr_t i = phys >> 12;

    if (i >= FT_PAGES) return;
    LOG_ERROR("frame %#lx: put on a frame without references. allocated at:", (unsigned long)phys);
    ksan_backtrace_buf(g_ft[i].alloc, g_ft[i].n_alloc);
    for (int k = 0; k < 2; k++) {
        LOG_ERROR("%s earlier put (count was %u):", k ? "second" : "last", (unsigned)g_ft[i].old_put[k]);
        ksan_backtrace_buf(g_ft[i].put[k], g_ft[i].n_put[k]);
    }
}
#else
#define ft_alloc(p) ((void)0)
#define ft_put(p, o) ((void)0)
#define ft_report(p) ((void)0)
#endif

static uintptr_t with_ref(uintptr_t phys) {
    if (phys) {
        buddy_page(phys)->refcount = 1;     /* nobody else can see a fresh frame */
        ft_alloc(phys);
    }
    return phys;
}

/* The buddy allocator and the pool are empty: the caches give pages back. */
static __attribute__((noinline, cold)) uintptr_t alloc_reclaimed(uintptr_t (*alloc)(void)) {
    uintptr_t phys = 0;

    for (int i = 0; !phys && i < RECLAIM_TRIES && cache_reclaim(RECLAIM_BATCH); i++) phys = alloc();
    return phys;
}

static uintptr_t low_page(void) { return buddy_alloc_pages(0); }

uintptr_t frame_alloc(void) {
    uintptr_t phys = buddy_alloc_pages(0);
    if (!phys) phys = pool_pop(true);
    if (!phys) phys = alloc_reclaimed(low_page);
    return with_ref(phys);
}

uintptr_t frame_alloc_user(void) {
    uintptr_t phys = buddy_alloc_page_user();
    if (!phys) phys = pool_pop(false);
    if (!phys) phys = alloc_reclaimed(buddy_alloc_page_user);
    return with_ref(phys);
}

uintptr_t frame_alloc_zeroed(void) {
    uintptr_t phys = pool_pop(true);
    if (phys)
        return with_ref(phys);
    phys = frame_alloc();
    if (phys)
        memset(phys_to_virt(phys), 0, PAGE_SIZE);
    return phys;
}

uintptr_t frame_alloc_user_zeroed(void) {
    uintptr_t phys = pool_pop(false);
    if (phys)
        return with_ref(phys);
    phys = frame_alloc_user();
    if (phys)
        clear_frame(phys);
    return phys;
}

uintptr_t frame_alloc_user_zeroed_spare(void) {
    if (buddy_free_pages_count(ZONE_LOW) + buddy_free_pages_count(ZONE_HIGH) < POOL_RESERVE)
        return 0;
    return frame_alloc_user_zeroed();
}

void frame_copy(uintptr_t dst, uintptr_t src) {
    memcpy(phys_to_virt(dst), phys_to_virt(src), PAGE_SIZE);
}

/* Counts change with one locked xadd: no spinlock, no interrupt toggling. */
static inline uint16_t ref_add(uint16_t *ref, int16_t delta) {
    asm volatile("lock xaddw %0, %1" : "+r"(delta), "+m"(*ref) : : "memory", "cc");
    return (uint16_t)delta;                 /* the value before the addition */
}

void get_frame(uintptr_t phys) {
    struct page *pg = buddy_page(phys & PAGING_ADDR_MASK);
    if (!pg)
        return;
    uint16_t old = ref_add(&pg->refcount, 1);
    if (old == 0 || old == 0xFFFFu)
        KERNEL_PANIC_HALT("get_frame: bad reference count");
}

void put_frame(uintptr_t phys) {
    phys &= PAGING_ADDR_MASK;
    struct page *pg = buddy_page(phys);
    if (!pg)
        return;
    uint16_t old = ref_add(&pg->refcount, -1);
    if (old == 0) {
        ft_report(phys);
        KERNEL_PANIC_HALT("put_frame: frame is not allocated");
    }
    ft_put(phys, old);
    if (old == 1)
        buddy_free_pages(phys);
}

int get_frame_refcount(uintptr_t phys) {
    struct page *pg = buddy_page(phys & PAGING_ADDR_MASK);
    return pg ? pg->refcount : -1;
}
