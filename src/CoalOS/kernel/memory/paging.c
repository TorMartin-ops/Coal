/**
 * @file paging.c
 * @brief Page-table walker, mapping operations and per-process address spaces.
 *
 * All tables are frames from the allocator and are reached through the kernel direct map, so there is
 * exactly one walker: paging_pte(). Only 4 KiB leaf mappings are created after boot; the 2 MiB pages of
 * the direct map are never split.
 */

#include <kernel/cpu/ipi.h>
#include <kernel/sync/bkl.h>
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/percpu.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/frame.h>
#include <kernel/cpu/msr.h>
#include <kernel/lib/string.h>
#include <kernel/memory/buddy.h>
#include <kernel/lib/assert.h>
#ifdef COAL_DEBUG_KERNEL
#include <kernel/debug/ksan.h>
#endif

void *g_kernel_page_directory_virt;
uintptr_t g_kernel_page_directory_phys;

static const uintptr_t LEVEL_SHIFT[4] = { 12, 21, 30, 39 };     /* PT, PD, PDPT, PML4 */

static inline pte_t *table_at(pte_t entry) {
    return phys_to_virt(entry & PAGING_ADDR_MASK);
}

static inline unsigned index_at(uintptr_t vaddr, unsigned level) {
    return (vaddr >> LEVEL_SHIFT[level]) & 0x1FF;
}

static inline pte_t *root_of(void *pd) {
    return phys_to_virt((uintptr_t)pd);
}

/* Occupancy maps. Each user page table (and the user half of each root) has a 64-bit map in its struct page: bit g is set
 * whenever entries 8g..8g+7 may be non-zero. A bit is set before the entry is written (paging_pte() marks the entry it returns,
 * next_table() and the clone mark what they install, fault_around() through paging_pte_mark()) and is only cleared when the
 * table is emptied, so fork and exit visit the few groups in use instead of all 64 of every table. A table without a struct
 * page reports every group. The debug kernel checks the map against the whole table. */
#define USER_HALF_MAP   ((1ull << (KERNEL_PML4_FIRST / 8)) - 1)   /* the root entries of user space */
#define KERNEL_HALF_MAP (~USER_HALF_MAP)

static inline struct page *ptmap_page(const pte_t *table) {
    return buddy_page(virt_to_phys(table) & ~(uintptr_t)(PAGE_SIZE - 1));
}

void paging_pte_mark(pte_t *entry) {
    struct page *pg = ptmap_page(entry);
    unsigned g = ((uintptr_t)entry & (PAGE_SIZE - 1)) >> 6;
    if (pg)
        __atomic_fetch_or(&pg->ptmap[g >> 5], 1u << (g & 31), __ATOMIC_RELEASE);
}

static inline void ptmap_set(struct page *pg, uint64_t m) {
    __atomic_store_n(&pg->ptmap[0], (uint32_t)m, __ATOMIC_RELAXED);
    __atomic_store_n(&pg->ptmap[1], (uint32_t)(m >> 32), __ATOMIC_RELEASE);
}

static inline void ptmap_clear(uintptr_t table_phys) {
    struct page *pg = buddy_page(table_phys);
    if (pg)
        ptmap_set(pg, 0);
}

static inline uint64_t ptmap_get(const pte_t *table) {
    struct page *pg = ptmap_page(table);
    uint64_t m = pg ? (uint64_t)__atomic_load_n(&pg->ptmap[1], __ATOMIC_ACQUIRE) << 32 | __atomic_load_n(&pg->ptmap[0], __ATOMIC_ACQUIRE)
                    : ~0ull;
#ifdef COAL_DEBUG_KERNEL
    for (unsigned i = 0; i < PTES_PER_TABLE; i++)
        if (table[i] && !(m & (1ull << (i >> 3))))
            ksan_report(KSAN_MEM, "paging: entry %u of table %p is set but not in its occupancy map", i, (const void *)table);
#endif
    return m;
}

/* Every flush below runs its local part and its shootdown with interrupts off. With them on, a clock event could switch the task
 * out in the middle: (1) the shootdown request is one global (ipi.c) and the task that runs next, here or on the CPU that now has
 * the big kernel lock, could start its own and overwrite it while targets still owe the first one: they would ack the second and
 * keep stale entries of the first (seen: a freed kernel stack's frames still mapped on CPU 0; the next task that got that stack
 * slot ran on another task's freed pages); (2) the task could resume on another CPU that did not do the local flush. */
void paging_flush_tlb(void) {
    uintptr_t flags = local_irq_save();

    write_cr3(read_cr3());
    if (g_ncpus > 1) tlb_flush_remote(0, true);
    local_irq_restore(flags);
}

void paging_flush_tlb_pd(void *pd) {
    uintptr_t flags = local_irq_save();

    write_cr3(read_cr3());
    if (g_ncpus > 1) tlb_flush_remote_pd((uintptr_t)pd, 0, true);
    local_irq_restore(flags);
}

void paging_invalidate_page_pd(void *pd, void *vaddr) {
    uintptr_t flags = local_irq_save();

    asm volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
    if (g_ncpus > 1) {
        if ((uintptr_t)vaddr >= USER_SPACE_MAX) tlb_flush_remote((uintptr_t)vaddr, false);     /* kernel mappings (stacks) are in every address space */
        else tlb_flush_remote_pd((uintptr_t)pd, (uintptr_t)vaddr, false);
    }
    local_irq_restore(flags);
}

void paging_invalidate_range_pd(void *pd, void *vaddr, uint32_t pages) {
    uintptr_t flags = local_irq_save();

    for (uint32_t i = 0; i < pages; i++) asm volatile("invlpg (%0)" : : "r"((uintptr_t)vaddr + (uintptr_t)i * PAGE_SIZE) : "memory");
    if (g_ncpus > 1) {
        if ((uintptr_t)vaddr >= USER_SPACE_MAX) tlb_flush_remote_range((uintptr_t)vaddr, pages);
        else tlb_flush_remote_pd_range((uintptr_t)pd, (uintptr_t)vaddr, pages);
    }
    local_irq_restore(flags);
}

/* Past this many pages one full flush is cheaper than an invlpg per page (here and on every CPU it reaches). */
#define FLUSH_ALL_PAGES 32

void paging_flush_user_range_pd(void *pd, uintptr_t vaddr, uint32_t pages) {
    if (pages <= FLUSH_ALL_PAGES) {
        paging_invalidate_range_pd(pd, (void *)vaddr, pages);
        return;
    }
    uintptr_t flags = local_irq_save();

    if (!((read_cr3() ^ (uintptr_t)pd) & ~0xFFFul)) write_cr3(read_cr3());
    if (g_ncpus > 1) tlb_flush_remote_pd((uintptr_t)pd, 0, true);
    local_irq_restore(flags);
}

void paging_invalidate_page(void *vaddr) {
    uintptr_t flags = local_irq_save();

    asm volatile("invlpg (%0)" : : "r"(vaddr) : "memory");
    if (g_ncpus > 1) tlb_flush_remote((uintptr_t)vaddr, false);
    local_irq_restore(flags);
}

/* The table that `entry` points to, allocating a zeroed one if absent and `create` is set. The kernel is preemptible and
 * the kernel page tables are changed without a lock (stacks, ioremap, kfence), so two tasks can both find the entry empty:
 * the table is published with a compare-and-swap and the loser uses the winner's, instead of replacing it (and with it
 * every mapping the winner had already put there). */
static pte_t *next_table(pte_t *entry, uintptr_t vaddr, bool create) {
    pte_t e = __atomic_load_n(entry, __ATOMIC_ACQUIRE);

    if (!(e & PAGE_PRESENT)) {
        if (!create)
            return NULL;
        uintptr_t table = frame_alloc_zeroed();
        if (!table)
            return NULL;
        ptmap_clear(table);
        if (vaddr < USER_SPACE_MAX)
            paging_pte_mark(entry);
        pte_t want = table | PAGE_PRESENT | PAGE_RW | (vaddr < USER_SPACE_MAX ? PAGE_USER : 0);
        pte_t none = 0;

        /* Published only once the table is zeroed. */
        if (__atomic_compare_exchange_n(entry, &none, want, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            e = want;
        } else {
            put_frame(table);                   /* somebody else was first */
            e = none;
            if (!(e & PAGE_PRESENT))
                return NULL;
        }
    }
    return (e & PAGE_HUGE) ? NULL : table_at(e);
}

pte_t *paging_pte(void *pd, uintptr_t vaddr, bool create) {
    pte_t *table = root_of(pd);

    for (unsigned level = 3; level > 0; level--) {
        table = next_table(&table[index_at(vaddr, level)], vaddr, create);
        if (!table)
            return NULL;
    }
    pte_t *pte = &table[index_at(vaddr, 0)];
    if (create && vaddr < USER_SPACE_MAX)
        paging_pte_mark(pte);               /* the caller may fill it (callers that pass create=false only change or clear present entries) */
    return pte;
}

int paging_map_single_4k(void *pd, uintptr_t vaddr, uintptr_t paddr, uint64_t flags) {
    if (((vaddr | paddr) & PAGING_OFFSET_MASK) || (vaddr < USER_SPACE_MIN))
        return -1;

    pte_t *pte = paging_pte(pd, vaddr, true);
    if (!pte)
        return -1;

    pte_t old = *pte;
    *pte = paddr | (flags & PAGING_FLAG_MASK) | PAGE_PRESENT;
    if (old & PAGE_PRESENT) {
        paging_invalidate_page_pd(pd, (void *)vaddr);
        put_frame(old);
    }
    return 0;
}

static bool table_is_empty(const pte_t *pt) {
    for (unsigned i = 0; i < PTES_PER_TABLE; i++)
        if (pt[i] & PAGE_PRESENT)
            return false;
    return true;
}

/* The page-directory entry that maps vaddr's 2 MiB span, or NULL if a table above it is absent. */
static pte_t *pde_for(void *pd, uintptr_t vaddr) {
    pte_t *table = root_of(pd);

    for (unsigned level = 3; level > 1; level--) {
        pte_t e = table[index_at(vaddr, level)];
        if (!(e & PAGE_PRESENT) || (e & PAGE_HUGE))
            return NULL;
        table = table_at(e);
    }
    return &table[index_at(vaddr, 1)];
}

int paging_unmap_range(void *pd, uintptr_t vaddr, size_t size) {
    if (vaddr & PAGING_OFFSET_MASK)
        return -1;
    uintptr_t end = vaddr + PAGE_ALIGN_UP(size);
    if (end < vaddr)
        return -1;                      /* wrapped past the top of the address space */

    for (uintptr_t a = vaddr; a < end;) {
        uintptr_t chunk_end = (a | 0x1FFFFFul) + 1;      /* end of this 2 MiB span */
        if (chunk_end > end || chunk_end < a)
            chunk_end = end;

        pte_t *pde = pde_for(pd, a);
        if (pde && (*pde & PAGE_PRESENT) && !(*pde & PAGE_HUGE)) {
            pte_t *pt = table_at(*pde);
            /* Runs of consecutive pages are flushed with one shootdown, and their frames are put back only after it: no CPU may still write to
             * a frame that is free. */
            pte_t gone[16];
            uintptr_t run = 0;
            unsigned n = 0;

            for (; a != chunk_end; a += PAGE_SIZE) {
                pte_t *pte = &pt[PT_INDEX(a)];
                bool present = *pte & PAGE_PRESENT;

                if (n && (!present || n == 16)) {
                    paging_invalidate_range_pd(pd, (void *)run, n);
                    while (n) put_frame(gone[--n]);
                }
                if (present) {
                    if (!n) run = a;
                    gone[n++] = *pte;
                    *pte = 0;
                }
            }
            if (n) {
                paging_invalidate_range_pd(pd, (void *)run, n);
                while (n) put_frame(gone[--n]);
            }
            /* Release a user table that no longer maps anything; kernel tables are shared and stay. */
            if (chunk_end <= USER_SPACE_MAX && table_is_empty(pt)) {
                pte_t table = *pde;

                /* Unlinked first, then every CPU with this address space flushes (also those only marked stale while they wait for the big
                 * kernel lock, and those whose page walk cached the entry after the pages' shootdown), then the frame goes back. */
                *pde = 0;
                if (g_ncpus > 1) {
                    uintptr_t f = local_irq_save();

                    tlb_flush_remote_pd_all_cpus((uintptr_t)pd);
                    local_irq_restore(f);
                }
                put_frame(table);
            }
        }
        a = chunk_end;
    }
    return 0;
}

int paging_get_physical_address_and_flags(void *pd, uintptr_t vaddr, uintptr_t *paddr_out, uint64_t *flags_out) {
    pte_t *pte = paging_pte(pd, vaddr, false);
    if (!pte || !(*pte & PAGE_PRESENT))
        return -1;
    *paddr_out = (*pte & PAGING_ADDR_MASK) | (vaddr & PAGING_OFFSET_MASK);
    *flags_out = *pte & PAGING_FLAG_MASK;
    return 0;
}

/* --- Device registers ------------------------------------------------------- */

volatile void *ioremap(uint64_t phys, size_t size) {
    static uintptr_t next = KERNEL_MMIO_VADDR_START + IOREMAP_OFFSET;
    uintptr_t first = PAGE_ALIGN_DOWN(phys), last = PAGE_ALIGN_UP(phys + size);
    uintptr_t va = next;

    if (va + (last - first) > KERNEL_MMIO_VADDR_END)
        return NULL;
    for (uintptr_t off = 0; off < last - first; off += PAGE_SIZE)
        if (paging_map_single_4k((void *)g_kernel_page_directory_phys, va + off, first + off,
                                 PAGE_PRESENT | PAGE_RW | PAGE_PCD | PAGE_PWT | PAGE_NX | PAGE_GLOBAL) != 0)
            return NULL;
    next += last - first;
    return (volatile void *)(va + (phys - first));
}

/* --- Per-process address spaces -------------------------------------------- */

uintptr_t paging_new_directory(void) {
    uintptr_t pd = frame_alloc();
    if (!pd)
        return 0;
    pte_t *root = phys_to_virt(pd), *kernel = g_kernel_page_directory_virt;
    struct page *pg = ptmap_page(root);
    if (pg)
        ptmap_set(pg, KERNEL_HALF_MAP);
    memset(root, 0, KERNEL_PML4_FIRST * sizeof(pte_t));               /* user half empty, kernel half shared */
    memcpy(root + KERNEL_PML4_FIRST, kernel + KERNEL_PML4_FIRST, (PTES_PER_TABLE - KERNEL_PML4_FIRST) * sizeof(pte_t));
    return pd;
}

/* Drops every frame below `table` (a table at `level`, 0 = page table) and the tables themselves. */
static void free_table(pte_t *table, unsigned level) {
    for (uint64_t m = ptmap_get(table); m; m &= m - 1) {
        for (unsigned i = (unsigned)__builtin_ctzll(m) * 8, end = i + 8; i < end; i++) {
            pte_t e = table[i];
            if (!(e & PAGE_PRESENT))
                continue;
            if (level)
                free_table(table_at(e), level - 1);
            put_frame(e);                       /* the leaf frame, or the table below */
            table[i] = 0;
        }
    }
}

void paging_free_user_space(void *pd) {
    pte_t *root = root_of(pd);

    for (uint64_t m = ptmap_get(root) & USER_HALF_MAP; m; m &= m - 1) {
        for (unsigned i = (unsigned)__builtin_ctzll(m) * 8, end = i + 8; i < end; i++) {
            if (!(root[i] & PAGE_PRESENT))
                continue;
            free_table(table_at(root[i]), 2);
            put_frame(root[i]);
            root[i] = 0;
        }
    }
    struct page *pg = ptmap_page(root);
    if (pg)
        ptmap_set(pg, KERNEL_HALF_MAP);
}

/* Copies the table `src` at `level` into `dst` (va: the user address of src's first entry); leaf frames are shared and
 * made copy-on-write (PAGE_SHARED ones stay writable). dst is a zeroed frame with a clear map. Only the groups of src's occupancy map
 * are visited, in ascending order. Every 8 groups visited (64 entries, at every level) the caller's `yield` may let other tasks
 * run, told the user address the copy has reached: everything below it is copied, nothing above it yet (ascending order keeps
 * that address monotonic, also across levels). False: the source may have changed, give up. Others may fill src while the copy
 * is out: its map is read again after every yield and every table below, for groups above the one being copied (that group's
 * entries are read as the copy reaches them), and dst's map always covers what dst holds, so a copy given up half-way is freed
 * by its maps. Returns CLONE_OK, CLONE_OOM or CLONE_ABANDONED. */
enum { CLONE_OK, CLONE_OOM, CLONE_ABANDONED };

static int clone_table(pte_t *dst, pte_t *src, unsigned level, uintptr_t va, bool (*yield)(void *, uintptr_t), void *ctx) {
    uint64_t m = ptmap_get(src), covered = m, used = 0;
    struct page *dpg = ptmap_page(dst);
    unsigned shift = 12 + 9 * level, visited = 0;

    if (dpg)
        ptmap_set(dpg, covered);                /* dst is filled only in the groups of src */
    while (m) {
        unsigned g = (unsigned)__builtin_ctzll(m);
        uint64_t above = ~((2ull << g) - 1);    /* the groups after g (g = 63: none) */

        if (yield && !(visited++ & 7)) {
            if (!yield(ctx, va + ((uintptr_t)g * 8 << shift)))
                return CLONE_ABANDONED;
            m = (m & ~above) | (ptmap_get(src) & above);   /* groups filled while others ran */
        }
        for (unsigned i = g * 8, end = i + 8; i < end; i++) {
            pte_t e = src[i];
            if (!(e & PAGE_PRESENT))
                continue;
            used |= 1ull << g;
            if (level == 0) {
                if ((e & PAGE_RW) && !(e & PAGE_SHARED)) {   /* both sides copy on first write */
                    e = (e & ~PAGE_RW) | PAGE_COW;
                    src[i] = e;
                }
                get_frame(e);
                dst[i] = e;
                continue;
            }
            uintptr_t child = frame_alloc_zeroed();
            if (!child)
                return CLONE_OOM;
            ptmap_clear(child);
            dst[i] = child | (e & PAGING_FLAG_MASK);   /* owned now: freed with the rest if cloning fails below */
            int rc = clone_table(phys_to_virt(child), table_at(e), level - 1, va + ((uintptr_t)i << shift), yield, ctx);
            if (rc != CLONE_OK)
                return rc;
            if (yield)
                m = (m & ~above) | (ptmap_get(src) & above);
        }
        m &= ~(1ull << g);
        if (dpg && (m & ~covered)) {            /* dst may get entries in the new groups: its map covers them first */
            covered |= m;
            ptmap_set(dpg, covered);
        }
    }
    if (dpg)
        ptmap_set(dpg, used);                   /* exact: groups the parent emptied are dropped */
    return CLONE_OK;
}

uintptr_t paging_clone_directory(void *src_pd, bool (*yield)(void *, uintptr_t), void *ctx, uintptr_t *abandoned) {
    uintptr_t child = paging_new_directory();
    if (!child)
        return 0;
    pte_t *src = root_of(src_pd), *dst = phys_to_virt(child);
    uint64_t m = ptmap_get(src) & USER_HALF_MAP;

    while (m) {
        unsigned g = (unsigned)__builtin_ctzll(m);
        uint64_t above = ~((2ull << g) - 1) & USER_HALF_MAP;

        for (unsigned i = g * 8, end = i + 8; i < end; i++) {
            if (!(src[i] & PAGE_PRESENT))
                continue;
            uintptr_t pdpt = frame_alloc_zeroed();
            int rc = CLONE_OOM;

            if (pdpt) {
                ptmap_clear(pdpt);
                paging_pte_mark(&dst[i]);
                dst[i] = pdpt | (src[i] & PAGING_FLAG_MASK);
                rc = clone_table(phys_to_virt(pdpt), table_at(src[i]), 2, (uintptr_t)i << 39, yield, ctx);
            }
            if (rc == CLONE_ABANDONED && abandoned) {
                *abandoned = child;             /* the caller frees the half-built copy, outside its lock (that takes long) */
                return 0;
            }
            if (rc != CLONE_OK) {
                paging_free_user_space((void *)child);
                put_frame(child);
                paging_flush_tlb_pd(src_pd);
                return 0;
            }
            if (yield)
                m = (m & ~above) | (ptmap_get(src) & above);   /* root entries made while others ran */
        }
        m &= ~(1ull << g);
    }
    paging_flush_tlb_pd(src_pd);                /* the parent's PTEs lost write access */
    return child;
}
