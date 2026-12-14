#include <kernel/process/elf_loader.h>
#include <kernel/process/elf.h>
#include <kernel/process/process.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/paging.h>
#include <kernel/lib/string.h>
#include <kernel/fs/vfs/fs_errno.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/kmalloc.h>

#define MAX_PHNUM       64
#define MAX_IMAGE_BYTES (1ul << 30)      /* sanity cap on the sum of all p_memsz */

static uint64_t seg_page_flags(uint32_t pf) {
    uint64_t f = PAGE_PRESENT | PAGE_USER;
    if (pf & PF_W) f |= PAGE_RW;
    if (!(pf & PF_X)) f |= PAGE_NX;
    return f;
}

/* Maps one page of a segment and copies the file bytes that land in it. */
static int load_page(void *pd, uintptr_t page, bool shared, uint64_t flags,
                     const uint8_t *src, size_t n, size_t dst_off) {
    uintptr_t phys = 0;
    uint64_t old_flags = 0;
    bool fresh = !shared;

    if (fresh) {
        phys = frame_alloc_user();
        if (!phys) return -ENOMEM;
    } else if (paging_get_physical_address_and_flags(pd, page, &phys, &old_flags) != 0) {
        return -ENOEXEC;
    }

    uint8_t *v = phys_to_virt(phys);
    if (fresh) memset(v, 0, PAGE_SIZE);
    if (n) memcpy(v + dst_off, src, n);

    if (!fresh) {                            /* page shared with the previous segment: union of rights */
        flags |= old_flags & PAGE_RW;
        if (!(old_flags & PAGE_NX)) flags &= ~PAGE_NX;
    }
    if (!fresh) get_frame(phys);             /* remapping releases the old reference */
    if (paging_map_single_4k(pd, page, phys, flags) != 0) {
        put_frame(phys);
        return -ENOMEM;
    }
    return 0;
}

/* Maps the file pages of a segment, private and straight from the page cache. Pages are brought in by the fault handler. The
 * last page may hold file bytes past p_filesz (the next section): when the segment is writable and has bss in that page
 * it is copied now with the tail zeroed. */
static int map_segment_cached(mm_struct_t *mm, struct file *backing, const char *name, const Elf64_Phdr *p, uintptr_t vaddr,
                              uintptr_t from, uintptr_t fend, uint64_t flags) {
    struct inode *ino = backing->vnode->inode;
    uintptr_t first = PAGE_ALIGN_DOWN(vaddr);
    uint32_t vf = VM_USER | VM_FILEMAP | VM_READ | ((p->p_flags & PF_W) ? VM_WRITE : 0) | ((p->p_flags & PF_X) ? VM_EXEC : 0);
    struct vm_filemap fm = { ino, (p->p_offset & ~(uint64_t)PAGING_OFFSET_MASK) + (from - first), name };
    int r = mc_attach(ino, &backing->path, false);

    if (r) return r;
    if (mm_map_file_fixed(mm, from, fend - from, vf, &fm) < 0) {
        mc_map_put(ino);
        return -ENOMEM;
    }
    uintptr_t file_end = vaddr + p->p_filesz, tail = PAGE_ALIGN_DOWN(file_end);

    if ((p->p_flags & PF_W) && (file_end & PAGING_OFFSET_MASK) && p->p_memsz > p->p_filesz && tail >= from) {
        uintptr_t src, copy;

        r = mc_get_page(ino, (fm.pgoff + (tail - from)) >> 12, &src);
        if (r) return r == -ENOMEM ? -ENOMEM : -ENOEXEC;
        copy = frame_alloc_user();
        if (!copy) { put_frame(src); return -ENOMEM; }
        frame_copy(copy, src);
        put_frame(src);
        memset((uint8_t *)phys_to_virt(copy) + (file_end - tail), 0, PAGE_SIZE - (file_end - tail));
        if (paging_map_single_4k(mm->pgd_phys, tail, copy, flags)) { put_frame(copy); return -ENOMEM; }
    }
    return 0;
}

int elf_load(mm_struct_t *mm, const void *file, size_t have, size_t size, struct file *backing, uintptr_t bias, uintptr_t limit, bool allow_interp, const char *name, elf_info_t *info) {
    const uint8_t *base = file;
    const Elf64_Ehdr *eh = file;
    const Elf64_Phdr *ph;
    uintptr_t prev_end = 0, mapped_end = 0, high = 0, total = 0, entry;
    bool entry_ok = false;

    if (have < sizeof(*eh) || (!backing && have != size) ||
        eh->e_ident[EI_MAG0] != ELFMAG0 || eh->e_ident[EI_MAG1] != ELFMAG1 ||
        eh->e_ident[EI_MAG2] != ELFMAG2 || eh->e_ident[EI_MAG3] != ELFMAG3 ||
        eh->e_ident[EI_CLASS] != ELFCLASS64 || eh->e_ident[EI_DATA] != ELFDATA2LSB ||
        eh->e_version != EV_CURRENT || (eh->e_type != ET_EXEC && eh->e_type != ET_DYN) ||
        eh->e_machine != EM_X86_64 ||
        eh->e_phentsize != sizeof(Elf64_Phdr) || eh->e_phnum == 0 || eh->e_phnum > MAX_PHNUM)
        return -ENOEXEC;
    if (eh->e_phoff > have || (size_t)eh->e_phnum * sizeof(Elf64_Phdr) > have - eh->e_phoff)
        return -ENOEXEC;
    if (eh->e_type != ET_DYN) bias = 0;
    else if (bias & PAGING_OFFSET_MASK) return -ENOEXEC;
    entry = eh->e_entry + bias;
    if (entry < USER_SPACE_MIN || entry >= limit)
        return -ENOEXEC;

    ph = (const Elf64_Phdr *)(base + eh->e_phoff);
    memset(info, 0, sizeof(*info));
    info->entry = entry;
    info->bias = bias;
    info->phent = sizeof(Elf64_Phdr);
    info->phnum = eh->e_phnum;

    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ph[i];
        uintptr_t vaddr = p->p_vaddr + bias, end;

        if (p->p_type == PT_INTERP) {
            if (!allow_interp || p->p_filesz < 2 || p->p_filesz > sizeof(info->interp) || p->p_offset > have ||
                p->p_filesz > have - p->p_offset || base[p->p_offset + p->p_filesz - 1] != 0 || info->interp[0])
                return -ENOEXEC;
            memcpy(info->interp, base + p->p_offset, p->p_filesz);
            continue;
        }
        if (p->p_type != PT_LOAD || p->p_memsz == 0) continue;

        end = vaddr + p->p_memsz;
        if (p->p_filesz > p->p_memsz || p->p_memsz > MAX_IMAGE_BYTES || end < vaddr ||
            vaddr < USER_SPACE_MIN || end > limit ||
            vaddr < prev_end ||                             /* sorted, non-overlapping */
            p->p_offset > size || p->p_filesz > size - p->p_offset)
            return -ENOEXEC;
        total += p->p_memsz;
        if (total > MAX_IMAGE_BYTES) return -ENOEXEC;
        prev_end = end;
        if (end > high) high = end;
        if ((p->p_flags & PF_X) && entry >= vaddr && entry < end) entry_ok = true;
        if (!info->phdr && eh->e_phoff >= p->p_offset &&
            eh->e_phoff - p->p_offset < p->p_filesz)
            info->phdr = vaddr + (eh->e_phoff - p->p_offset);
    }
    if (!prev_end || !entry_ok) return -ENOEXEC;
    info->brk = PAGE_ALIGN_UP(high);

    for (unsigned i = 0; i < eh->e_phnum; i++) {
        const Elf64_Phdr *p = &ph[i];
        if (p->p_type != PT_LOAD || p->p_memsz == 0) continue;

        uintptr_t vaddr = p->p_vaddr + bias;
        uint64_t flags = seg_page_flags(p->p_flags);
        uintptr_t first = PAGE_ALIGN_DOWN(vaddr);
        uintptr_t last = PAGE_ALIGN_UP(vaddr + p->p_memsz);
        uintptr_t vma_start = first < mapped_end ? mapped_end : first;

        uintptr_t fend = PAGE_ALIGN_UP(vaddr + p->p_filesz);
        bool cached = backing && p->p_filesz && first >= mapped_end && ((p->p_offset ^ vaddr) & PAGING_OFFSET_MASK) == 0;
        uintptr_t cache_from = first;

        if (cached) {                       /* the file pages come from the page cache */
            int r = map_segment_cached(mm, backing, name, p, vaddr, cache_from, fend, flags);
            if (r) return r;
        } else {
            cached = false;
        }
        for (uintptr_t pg = first; pg < last; pg += PAGE_SIZE) {
            if (cached && pg >= cache_from) break;                  /* only a page shared with the previous segment is copied */
            uintptr_t lo = pg < vaddr ? vaddr : pg;
            uintptr_t file_end = vaddr + p->p_filesz;
            uintptr_t hi = pg + PAGE_SIZE < file_end ? pg + PAGE_SIZE : file_end;
            size_t n = hi > lo ? hi - lo : 0;
            int r;

            if (!n && pg >= mapped_end) continue;       /* no file bytes: the anonymous VMA below faults in zero pages */
            uint64_t off = p->p_offset + (lo - vaddr);
            const uint8_t *src = base + off;
            uint8_t *bounce = NULL;
            if (n && (off > have || n > have - off)) {  /* beyond the head that was read: from the file itself */
                if (!backing) return -ENOEXEC;
                if (!(bounce = kmalloc(PAGE_SIZE))) return -ENOMEM;
                if (vfs_pread(backing, bounce, n, (off_t)off) != (ssize_t)n) { kfree(bounce); return -ENOEXEC; }
                src = bounce;
            }
            r = load_page(mm->pgd_phys, pg, pg < mapped_end, flags, src, n, lo - pg);
            kfree(bounce);
            if (r) return r;
        }

        if (cached) vma_start = vma_start < fend ? fend : vma_start;
        if (vma_start < last) {
            uint32_t vf = VM_USER | VM_ANONYMOUS | VM_READ |
                          ((p->p_flags & PF_W) ? VM_WRITE : 0) | ((p->p_flags & PF_X) ? VM_EXEC : 0);
            if (!insert_vma(mm, vma_start, last, vf)) return -ENOMEM;
            mm_name_range(mm, vma_start, last, name, (p->p_offset & ~(uint64_t)PAGING_OFFSET_MASK) + (vma_start - first));
        }
        mapped_end = last;
    }
    return 0;
}
