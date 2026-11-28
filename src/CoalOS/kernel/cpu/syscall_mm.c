/**
 * @file syscall_mm.c
 * @brief Memory system calls: brk, anonymous mmap, munmap, mprotect, madvise.
 */

#include "syscall_internal.h"
#include <kernel/memory/mm.h>
#include <kernel/memory/paging.h>

#define MAP_GROWSDOWN   0x0100
#define MAP_NORESERVE   0x4000
#define MAP_POPULATE    0x8000
#define MAP_STACK       0x20000

static uint32_t vm_rights(uint32_t prot) {
    return ((prot & PROT_READ) ? VM_READ : 0) | ((prot & PROT_WRITE) ? VM_READ | VM_WRITE : 0) |
           ((prot & PROT_EXEC) ? VM_READ | VM_EXEC : 0);
}

static bool user_range(uintptr_t addr, size_t len) {
    return !(addr & (PAGE_SIZE - 1)) && len && addr >= USER_SPACE_MIN && addr + len > addr && addr + len <= USER_SPACE_MAX;
}

long sc_brk(uintptr_t addr) {
    pcb_t *p = get_current_process();
    uintptr_t top = p->mm->end_brk;

    if (addr > top && !rlimit_vm_allowed(p, PAGE_ALIGN_UP(addr) - PAGE_ALIGN_UP(top)))
        return top;                                 /* brk reports failure by returning the old break */
    return mm_brk(p->mm, addr);
}

/* Anonymous memory, or for a private file mapping a copy of the file range taken now. */
long sc_mmap(uintptr_t addr, size_t len, uint32_t prot, uint32_t flags, int fd, long off) {
    bool file = !(flags & MAP_ANONYMOUS);
    uint32_t rights = vm_rights(prot);
    uint32_t vm = VM_ANONYMOUS | VM_USER | (file ? (VM_READ | VM_WRITE) : rights);

    if (file && (flags & MAP_SHARED)) return -ENOSYS;           /* shared file mappings are not supported */
    if (!len) return -EINVAL;
    if (file && (off < 0 || (off & (PAGE_SIZE - 1)))) return -EINVAL;
    len = PAGE_ALIGN_UP(len);
    if (flags & MAP_SHARED) vm |= VM_SHARED;
    if (flags & MAP_GROWSDOWN) vm |= VM_GROWS_DOWN;

    if (!rlimit_vm_allowed(get_current_process(), len)) return -ENOMEM;
    mm_struct_t *mm = get_current_process()->mm;
    long at;
    if (flags & MAP_FIXED) {                        /* replaces what was mapped there */
        if (!user_range(addr, len)) return -EINVAL;
        long rc = remove_vma_range(mm, addr, len);
        if (rc < 0) return rc;
        at = insert_vma(mm, addr, addr + len, vm) ? (long)addr : -ENOMEM;
    } else {
        at = mm_mmap_anon(mm, addr, len, vm);
    }
    if (at < 0 || !file) return at;

    long n = sc_pread64((uint32_t)fd, (uintptr_t)at, len, off);
    long rc = n < 0 ? n : (rights == (VM_READ | VM_WRITE) ? 0 : mm_protect(mm, (uintptr_t)at, len, rights));
    if (rc < 0) { remove_vma_range(mm, (uintptr_t)at, len); return rc == -ESPIPE ? -ENODEV : rc; }
    return at;
}

long sc_munmap(uintptr_t addr, size_t len) {
    if (!user_range(addr, PAGE_ALIGN_UP(len))) return -EINVAL;
    return remove_vma_range(get_current_process()->mm, addr, PAGE_ALIGN_UP(len));
}

long sc_mprotect(uintptr_t addr, size_t len, uint32_t prot) {
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    return mm_protect(get_current_process()->mm, addr, len, vm_rights(prot));
}

#define MADV_DONTNEED   4
#define MADV_FREE       8

/* Advice does not change behaviour, except that DONTNEED on private anonymous memory must read back as zeros. */
long sc_madvise(uintptr_t addr, size_t len, int advice) {
    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (advice < 0 || (advice > 25 && advice < 100) || advice > 103) return -EINVAL;
    if (advice != MADV_DONTNEED && advice != MADV_FREE) return 0;
    if (!len) return 0;
    len = PAGE_ALIGN_UP(len);
    if (!user_range(addr, len)) return -ENOMEM;
    mm_struct_t *mm = get_current_process()->mm;
    for (uintptr_t a = addr; a < addr + len; a += PAGE_SIZE) {
        uint32_t f = mm_vma_flags(mm, a);
        if (!f) return -ENOMEM;
        if (f & VM_SHARED) return -EINVAL;
    }
    return advice == MADV_FREE ? 0 : mm_zap(mm, addr, len);
}

/* Locking memory is meaningless without swap: only the arguments are checked. */
long sc_mlock(uintptr_t addr, size_t len) {
    (void)addr;
    return len > (size_t)-1 - PAGE_SIZE ? -ENOMEM : 0;
}
long sc_munlock(uintptr_t addr, size_t len) { return sc_mlock(addr, len); }
long sc_mlockall(int flags) { return flags & ~7 || !(flags & 3) ? -EINVAL : 0; }
long sc_munlockall(void) { return 0; }

long sc_msync(uintptr_t addr, size_t len, int flags) {
    (void)len;
    if ((addr & (PAGE_SIZE - 1)) || (flags & ~7) || ((flags & 1) && (flags & 4))) return -EINVAL;
    return 0;                                       /* nothing is file-backed and shared, so nothing to write back */
}

#define MREMAP_MAYMOVE  1
#define MREMAP_FIXED    2

/* Anonymous private memory only: a move copies the pages. */
long sc_mremap(uintptr_t old, size_t oldlen, size_t newlen, uint32_t flags, uintptr_t newaddr) {
    pcb_t *p = get_current_process();
    mm_struct_t *mm = p->mm;

    if ((old & (PAGE_SIZE - 1)) || !newlen || (flags & ~3u) || ((flags & MREMAP_FIXED) && !(flags & MREMAP_MAYMOVE)))
        return -EINVAL;
    if (flags & MREMAP_FIXED) return -ENOSYS;
    oldlen = oldlen ? PAGE_ALIGN_UP(oldlen) : 0;
    newlen = PAGE_ALIGN_UP(newlen);
    if (!oldlen || !user_range(old, oldlen)) return -EINVAL;
    uint32_t vm = mm_vma_flags(mm, old);
    if (!vm) return -EFAULT;
    if (vm & VM_SHARED) return -EINVAL;
    for (uintptr_t a = old; a < old + oldlen; a += PAGE_SIZE)
        if (!mm_vma_flags(mm, a)) return -EFAULT;
    if (newlen == oldlen) return old;
    if (newlen < oldlen) {
        long rc = remove_vma_range(mm, old + newlen, oldlen - newlen);
        return rc < 0 ? rc : (long)old;
    }
    if (!rlimit_vm_allowed(p, newlen - oldlen)) return -ENOMEM;
    uint32_t keep = vm & (VM_READ | VM_WRITE | VM_EXEC);
    intptr_t at = mm_mmap_anon(mm, old + oldlen, newlen - oldlen, keep);      /* try to extend in place */
    if (at == (intptr_t)(old + oldlen)) return old;
    if (at > 0) remove_vma_range(mm, (uintptr_t)at, newlen - oldlen);
    if (!(flags & MREMAP_MAYMOVE)) return -ENOMEM;
    at = mm_mmap_anon(mm, 0, newlen, VM_READ | VM_WRITE);
    if (at < 0) return at;
    uint8_t buf[PAGE_SIZE];
    for (size_t off = 0; off < oldlen; off += PAGE_SIZE) {
        if (copy_from_user(buf, (const void *)(old + off), PAGE_SIZE) != 0 || copy_to_user((void *)(at + off), buf, PAGE_SIZE) != 0) {
            remove_vma_range(mm, (uintptr_t)at, newlen);
            return -EFAULT;
        }
    }
    if (keep != (VM_READ | VM_WRITE)) mm_protect(mm, (uintptr_t)at, newlen, keep);
    remove_vma_range(mm, old, oldlen);
    return at;
}
