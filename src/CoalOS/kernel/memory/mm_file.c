/**
 * @file mm_file.c
 * @brief Shared file mappings: write-back of the pages a process wrote.
 *
 * A MAP_SHARED mapping of a file is filled with a copy of the file at mmap time and its pages are shared with fork
 * children, so every process that inherited it sees the same memory. What the processes write reaches the file when they
 * ask (msync), when the range is unmapped and when the address space goes away: the dirty pages of the VMA are written at
 * their file offset, never past the end of the file. Other openers of the file do not see the changes before that.
 */
#define LOG_MODULE "mmfile"

#include <kernel/memory/mm.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/lib/rbtree.h>
#include <kernel/lib/string.h>

static bool shared_file(const vma_struct_t *v) {
    return (v->vm_flags & VM_SHFILE) && v->name && (v->vm_flags & VM_WRITE);
}

void mm_clean_range(mm_struct_t *mm, uintptr_t start, uintptr_t end) {
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (uintptr_t a = start; a < end; a += PAGE_SIZE) {
        pte_t *pte = paging_pte(mm->pgd_phys, a, false);
        if (pte && (*pte & PAGE_PRESENT) && (*pte & PAGE_DIRTY)) {
            *pte &= ~PAGE_DIRTY;
            paging_invalidate_page((void *)a);
        }
    }
    spinlock_release_irqrestore(&mm->lock, flags);
}

bool mm_has_shared_file(mm_struct_t *mm) {
    bool any = false;
    uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);

    for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n && !any; n = rb_node_next(n))
        any = shared_file(rb_entry(n, vma_struct_t, rb_node));
    spinlock_release_irqrestore(&mm->lock, flags);
    return any;
}

/* Writes the dirty pages of [start, end) of shared file mappings. One page is copied out under the lock, written outside. */
int mm_file_sync(mm_struct_t *mm, uintptr_t start, uintptr_t end) {
    uint8_t *page = kmalloc(PAGE_SIZE);
    int rc = 0;
    uintptr_t a = PAGE_ALIGN_DOWN(start);

    if (!page)
        return -ENOMEM;
    while (a < end && !rc) {
        char name[256];
        uint64_t off = 0;
        bool dirty = false, more = true;
        uintptr_t flags = spinlock_acquire_irqsave(&mm->lock);
        vma_struct_t *v = NULL;

        for (struct rb_node *n = rb_tree_first(&mm->vma_tree); n; n = rb_node_next(n)) {      /* first VMA ending above a */
            vma_struct_t *c = rb_entry(n, vma_struct_t, rb_node);
            if (c->vm_end > a) { v = c; break; }
        }
        if (!v || v->vm_start >= end) {
            more = false;
        } else if (!shared_file(v)) {
            a = v->vm_end;
        } else {
            if (a < v->vm_start)
                a = v->vm_start;
            pte_t *pte = paging_pte(mm->pgd_phys, a, false);
            if (pte && (*pte & PAGE_PRESENT) && (*pte & PAGE_DIRTY)) {
                memcpy(page, phys_to_virt(*pte & PAGING_ADDR_MASK), PAGE_SIZE);
                *pte &= ~PAGE_DIRTY;
                paging_invalidate_page((void *)a);
                strncpy(name, v->name, sizeof name - 1);
                name[sizeof name - 1] = 0;
                off = v->pgoff + (a - v->vm_start);
                dirty = true;
            }
            a += PAGE_SIZE;
        }
        spinlock_release_irqrestore(&mm->lock, flags);
        if (!more)
            break;
        if (!dirty)
            continue;

        file_t *f;
        if (vfs_open(name, O_RDWR, 0, &f) != 0)
            continue;                           /* the file is gone or no longer writable: nothing to write to */
        struct kstat st;
        size_t n = PAGE_SIZE;
        if (vfs_getattr(&f->path, &st) == 0) {
            if (off >= (uint64_t)st.st_size) n = 0;
            else if (st.st_size - off < n) n = (size_t)(st.st_size - off);       /* never grows the file */
        }
        if (n && vfs_pwrite(f, page, n, (off_t)off) < 0)
            rc = -EIO;
        vfs_close(f);
    }
    kfree(page);
    return rc;
}
