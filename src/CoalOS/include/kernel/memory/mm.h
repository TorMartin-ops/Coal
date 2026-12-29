/**
 * @file mm.h
 * @brief Per-process address spaces: VMAs, demand paging, copy-on-write.
 *
 * A VMA describes a page-aligned user range [vm_start, vm_end) with
 * permissions. Pages are mapped lazily: the first touch of an anonymous page
 * allocates a zeroed frame. File-backed VMAs are not implemented (their faults
 * are rejected). VMAs never overlap and never cover the first 64 KiB or kernel
 * space. Functions taking an mm lock mm->lock themselves.
 *
 * Return values: 0 or a positive result on success, negative errno on failure.
 */
#ifndef MM_H
#define MM_H

#include <kernel/core/types.h>
#include <kernel/memory/paging.h>
#include <kernel/sync/spinlock.h>
#include <kernel/sync/mutex.h>
#include <kernel/lib/rbtree.h>

#define VM_READ         0x00000001
#define VM_WRITE        0x00000002
#define VM_EXEC         0x00000004
#define VM_SHARED       0x00000008
#define VM_GROWS_DOWN   0x00000010  /* stack: grows towards lower addresses on demand */
#define VM_ANONYMOUS    0x00000020
#define VM_FILEBACKED   0x00000040
#define VM_USER         0x00000080
#define VM_HEAP         0x00000100
#define VM_STACK        0x00000200
#define VM_FILEMAP      0x00000400  /* pages come from the page cache of `inode` (pagecache.h) */
#define VM_NOMAYWRITE   0x00000800  /* the maximum protection excludes write: a shared mapping of a descriptor not open for writing */
#define VM_SYSVSHM      0x00001000  /* an attachment of a System V segment: copies and removals are counted (shm.h) */

#define MM_STACK_MAX    (8ul * 1024 * 1024)     /* a VM_GROWS_DOWN VMA may grow to this size */
#define MM_BRK_MAX      (256ul * 1024 * 1024)
#define MM_MMAP_BASE    0x00007F0000000000ul    /* anonymous mmap placement window */
#define MM_MMAP_LIMIT   0x00007FFF00000000ul

struct inode;

typedef struct vma_struct {
    uintptr_t vm_start;         /* inclusive, page aligned */
    uintptr_t vm_end;           /* exclusive, page aligned */
    uint32_t vm_flags;
    uint64_t page_prot;         /* PTE flags, derived from vm_flags */
    struct rb_node rb_node;
    struct mm_struct *vm_mm;
    const char *name;           /* the mapped file's path or [vdso], interned (never freed); NULL for anonymous memory */
    uint64_t pgoff;             /* byte offset in the file of vm_start */
    struct inode *inode;        /* VM_FILEMAP: the mapped file; the VMA counts as a user of its page cache */
    struct vma_struct *rm_next, *rm_prev;   /* the VMAs of that file (pcache->vmas), under the cache's lock */
} vma_struct_t;

typedef struct mm_struct {
    struct rb_tree vma_tree;    /* ordered by vm_start */
    void *pgd_phys;             /* physical address of the PML4 */
    spinlock_t lock;            /* protects the VMA tree */
    uint64_t seq;               /* mm_changed() count: dup_mm sees whether the parent changed while it let others run */
    mutex_t fork_lock;          /* dup_mm of this address space, one at a time (zeroed = unlocked) */
    void *copier;               /* the task copying this address space (dup_mm), under lock */
    uintptr_t copy_cursor;      /* while copier is set: the copy has passed the user addresses below this (a write there restarts it) */
    int map_count;
    int users;                  /* threads and vfork parents sharing this address space */
    uintptr_t start_code, end_code;
    uintptr_t start_data, end_data;
    uintptr_t start_brk, end_brk;   /* program break (see mm_brk()) */
    uintptr_t start_stack;
    uintptr_t mmap_base;        /* where the search for free address space starts (randomised by exec) */
} mm_struct_t;

/** With mm->lock held, after a change of the VMA tree, of VMA rights or of which page tables and frames are mapped (not a fault that
 *  fills or copies a page): dup_mm() then abandons a copy it let others interrupt. */
static inline void mm_changed(mm_struct_t *mm) { mm->seq++; }

/** New empty address space around an existing page directory. */
mm_struct_t *create_mm(void *pgd_phys);

/** Another task shares mm. mm_put() drops one; the last one destroys the address space (never the one that is loaded). */
void mm_get(mm_struct_t *mm);
bool mm_get_unless_zero(mm_struct_t *mm);
void mm_put(mm_struct_t *mm);

/** Writes len bytes into mm's memory at addr from the kernel, faulting pages in and breaking copy-on-write. -EFAULT if unmapped. */
int mm_poke(mm_struct_t *mm, uintptr_t addr, const void *src, size_t len);

/** A kernel pointer (direct map) to the 4-byte aligned word at addr, with the page present and, for write, private to mm.
 *  NULL if the word is not mapped. Valid until the mapping is removed; use atomic operations on it. */
uint32_t *mm_user_word(mm_struct_t *mm, uintptr_t addr, bool write);

/** Checks that [start, start+length) is mapped and private (-ENOMEM, -EINVAL), and with drop removes its pages but keeps the
 *  VMAs (MADV_DONTNEED). The check and the removal are one step. */
int mm_zap(mm_struct_t *mm, uintptr_t start, size_t length, bool drop);

/** The flags of the VMA containing addr, 0 if unmapped. */
uint32_t mm_vma_flags(mm_struct_t *mm, uintptr_t addr);

/** Is any part of [start, end) mapped? */
bool mm_range_mapped(mm_struct_t *mm, uintptr_t start, uintptr_t end);

/** The lowest VMA left of the System V attachment made at addr, or false. *ino is NULL for the first call, which finds the
 *  segment's file; the next ones only take VMAs of that file. */
bool mm_shm_next(mm_struct_t *mm, uintptr_t addr, const struct inode **ino, uintptr_t *start, size_t *len);

/** The physical address behind addr when it lies in a shared mapping, else 0 (futex keys). */
uintptr_t mm_shared_phys(mm_struct_t *mm, uintptr_t addr);

/** Free all VMAs, user pages and user page tables and the mm itself. The page
 *  directory frame is not freed; its owner releases it with put_frame(). */
void destroy_mm(mm_struct_t *mm);

/** A string that lives for ever and is shared by all VMAs naming the same file; NULL when the table is full. */
const char *mm_intern_name(const char *path);
/** The interned copy of path if one exists, else NULL. */
const char *mm_find_name(const char *path);

/** Names the VMAs of [start, end) (the file a mapping comes from, for /proc/self/maps). */
void mm_name_range(mm_struct_t *mm, uintptr_t start, uintptr_t end, const char *name, uint64_t pgoff);

/** 1 if the page at addr is mapped and present, 0 if mapped but not yet touched, -1 if no VMA covers it. */
int mm_page_state(mm_struct_t *mm, uintptr_t addr);

/** What a file mapping maps: the inode (its page cache must have been attached with pc_attach, which counted this
 *  mapping), the byte offset of the start and the interned name. */
struct inode;
struct vm_filemap { struct inode *inode; uint64_t pgoff; const char *name; };

/** Like mm_map_fixed / mm_mmap_anon, for a VM_FILEMAP mapping: the VMA is created with its file in one step. On success
 *  the VMA owns the mapping count of pc_attach; on failure the caller releases it. */
intptr_t mm_map_file_fixed(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t vm_flags, const struct vm_filemap *fm);
intptr_t mm_mmap_file(mm_struct_t *mm, uintptr_t hint, size_t len, uint32_t vm_flags, const struct vm_filemap *fm);

/** Describes the VMA at addr (bounds, flags, file offset) or says there is none, for the log. */
void mm_describe(mm_struct_t *mm, uintptr_t addr, char *out, size_t cap);

/** Drops the pages of ino's mappings in mm from page `first` of the file on that are the cache's own frames (the file got
 *  shorter): the next access faults and gets SIGBUS. Private copies stay. */
void mm_zap_file(mm_struct_t *mm, struct inode *ino, uint64_t first);

/** The inodes of the writable shared file mappings in [start, end), at most `max` of them (msync, munmap). */
int mm_shared_file_inodes(mm_struct_t *mm, uintptr_t start, uintptr_t end, struct inode **out, int max);

/** The Linux /proc/<pid>/maps text of mm, at most cap bytes. @return the length. */
size_t mm_render_maps(mm_struct_t *mm, char *out, size_t cap);

/** Add a VMA. start and end must be page aligned with start < end and lie in
 *  [USER_SPACE_MIN, USER_SPACE_MAX). NULL on overlap, bad range or OOM. */
vma_struct_t *insert_vma(mm_struct_t *mm, uintptr_t start, uintptr_t end, uint32_t vm_flags);

/** munmap: unmap and free [start, start+length), splitting or trimming VMAs. */
int remove_vma_range(mm_struct_t *mm, uintptr_t start, size_t length);

/** mmap with MAP_FIXED: replaces whatever is mapped in [start, start+length) by a new VMA in one step, so no other thread
 *  can map or fault the range in between. @return start or -errno. */
intptr_t mm_map_fixed(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t vm_flags);

/** mremap of private memory, atomically: shrinks, grows in place, or (may_move) moves the pages to a new range without
 *  copying them. @return the address or -errno. */
intptr_t mm_remap(mm_struct_t *mm, uintptr_t old, size_t oldlen, size_t newlen, bool may_move);

/** mprotect: give [start, start+length) the VM_READ/VM_WRITE/VM_EXEC rights in prot_flags (0: none). Splits VMAs;
 *  -ENOMEM if part of the range is not mapped. */
int mm_protect(mm_struct_t *mm, uintptr_t start, size_t length, uint32_t prot_flags);

/** Bytes of address space covered by the VMAs (for RLIMIT_AS). */
size_t mm_total_vm(mm_struct_t *mm);

/** Move the program break (Linux brk semantics). new_brk == 0 queries.
 *  @return the resulting break; unchanged if the request could not be met. */
uintptr_t mm_brk(mm_struct_t *mm, uintptr_t new_brk);

/** Create an anonymous mapping of len bytes. hint is used if that range is free.
 *  @return the address, or -ENOMEM / -EINVAL. */
intptr_t mm_mmap_anon(mm_struct_t *mm, uintptr_t hint, size_t len, uint32_t vm_flags);

/** Resolve a page fault in a user address space: demand-zero page, stack
 *  growth, copy-on-write.
 *  @return VM_FAULT_OK, VM_FAULT_SEGV or VM_FAULT_OOM (paging_fault.h). */
int mm_fault(mm_struct_t *mm, uintptr_t addr, uint32_t error_code);

/** Check that [addr, addr+len) is covered by VMAs allowing the access. With
 *  populate, also faults every page in (and breaks copy-on-write for writes) so
 *  that the kernel can then touch it without taking a page fault. */
bool mm_access_ok(mm_struct_t *mm, uintptr_t addr, size_t len, bool write, bool populate);

/** Duplicate an address space for fork: new page directory with copy-on-write
 *  pages (paging_clone_directory) and copies of all VMAs and brk/stack fields.
 *  The child's pgd_phys is owned by the caller (release with put_frame() after
 *  destroy_mm()). NULL on failure; the parent is unchanged. */
mm_struct_t *dup_mm(mm_struct_t *parent);

#endif /* MM_H */
