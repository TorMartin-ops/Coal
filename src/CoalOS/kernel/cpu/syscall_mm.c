/**
 * @file syscall_mm.c
 * @brief Memory system calls: brk, anonymous mmap, munmap, mprotect, madvise.
 */

#include "syscall_internal.h"
#include <kernel/memory/mm.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/kmalloc.h>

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

/* Records the file a mapping came from, for /proc/self/maps. */
static void name_mapping(mm_struct_t *mm, uintptr_t at, size_t len, int fd, long off) {
    sys_file_t *sf = sys_file_get((uint32_t)fd);
    char *path;

    if (!sf) return;
    path = kmalloc(PATH_MAX_SYS);
    if (path && sf->vfs_file->path.dentry && d_path(&sf->vfs_file->path, path, PATH_MAX_SYS) > 0)
        mm_name_range(mm, at, at + len, mm_intern_name(path), (uint64_t)off);
    kfree(path);
    sys_file_put(sf);
}

/* Anonymous memory, or for a private file mapping a copy of the file range taken now. */
long sc_mmap(uintptr_t addr, size_t len, uint32_t prot, uint32_t flags, int fd, long off) {
    bool file = !(flags & MAP_ANONYMOUS);
    uint32_t rights = vm_rights(prot);
    uint32_t vm = VM_ANONYMOUS | VM_USER | (file ? (VM_READ | VM_WRITE) : rights);

    if (!len) return -EINVAL;
    if (file && (off < 0 || (off & (PAGE_SIZE - 1)))) return -EINVAL;
    len = PAGE_ALIGN_UP(len);
    if (flags & MAP_SHARED) vm |= VM_SHARED | (file ? VM_SHFILE : 0);
    if (file) {                                                     /* the descriptor must be open for reading */
        sys_file_t *rf = sys_file_get(fd);

        if (!rf) return -EBADF;
        int racc = (int)(rf->vfs_file->flags & O_ACCMODE);
        sys_file_put(rf);
        if (racc == O_WRONLY) return -EACCES;
    }
    if (file && (flags & MAP_SHARED) && (prot & PROT_WRITE)) {      /* writing needs a descriptor that may write */
        sys_file_t *sf = sys_file_get(fd);
        int acc = sf ? (int)(sf->vfs_file->flags & O_ACCMODE) : -1;

        if (sf) sys_file_put(sf);
        if (!sf) return -EBADF;
        if (acc != O_RDWR) return -EACCES;
    }
    if (flags & MAP_GROWSDOWN) vm |= VM_GROWS_DOWN;

    if (!rlimit_vm_allowed(get_current_process(), len)) return -ENOMEM;
    mm_struct_t *mm = get_current_process()->mm;
    long at;
    if (flags & MAP_FIXED) {                        /* replaces what was mapped there */
        if (!user_range(addr, len)) return -EINVAL;
        at = mm_map_fixed(mm, addr, len, vm);
    } else {
        at = mm_mmap_anon(mm, addr, len, vm);
    }
    if (at < 0 || !file) return at;

    long n = sc_pread64((uint32_t)fd, (uintptr_t)at, len, off);
    if (n >= 0) name_mapping(mm, (uintptr_t)at, len, fd, off);
    if (n >= 0 && (vm & VM_SHFILE)) {
        mm_clean_range(mm, (uintptr_t)at, (uintptr_t)at + len);
        mm_file_register(mm);
    }      /* the fill is not a write by the program */
    long rc = n < 0 ? n : (rights == (VM_READ | VM_WRITE) ? 0 : mm_protect(mm, (uintptr_t)at, len, rights));
    if (rc < 0) { remove_vma_range(mm, (uintptr_t)at, len); return rc == -ESPIPE ? -ENODEV : rc; }
    return at;
}

long sc_munmap(uintptr_t addr, size_t len) {
    if (!user_range(addr, PAGE_ALIGN_UP(len))) return -EINVAL;
    mm_file_sync(get_current_process()->mm, addr, addr + PAGE_ALIGN_UP(len));         /* shared file mappings keep what was written */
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
    return mm_zap(mm, addr, len, advice == MADV_DONTNEED);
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
    if ((addr & (PAGE_SIZE - 1)) || (flags & ~7) || ((flags & 1) && (flags & 4))) return -EINVAL;
    if (!len) return 0;
    if (addr + len < addr || addr + len > USER_SPACE_MAX) return -ENOMEM;
    for (uintptr_t a = addr; a < addr + len; a += PAGE_SIZE)
        if (!mm_vma_flags(get_current_process()->mm, a)) return -ENOMEM;
    return mm_file_sync(get_current_process()->mm, addr, addr + PAGE_ALIGN_UP(len));
}

/* mincore(2): one byte per page, bit 0 set when the page is in memory. Unmapped pages are ENOMEM. */
long sc_mincore(uintptr_t addr, size_t len, uintptr_t vec) {
    mm_struct_t *mm = get_current_process()->mm;
    size_t pages = (len + PAGE_SIZE - 1) / PAGE_SIZE;
    uint8_t *k;
    long rc = 0;

    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    if (addr + len < addr || addr + pages * PAGE_SIZE > USER_SPACE_MAX) return -ENOMEM;
    if (!pages) return 0;
    k = kmalloc(pages);
    if (!k) return -ENOMEM;
    for (size_t i = 0; i < pages && !rc; i++) {
        int r = mm_page_state(mm, addr + i * PAGE_SIZE);
        if (r < 0) rc = -ENOMEM;
        else k[i] = (uint8_t)r;
    }
    if (!rc && copy_to_user((void *)vec, k, pages) != 0) rc = -EFAULT;
    kfree(k);
    return rc;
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
    if (newlen > oldlen && !rlimit_vm_allowed(p, newlen - oldlen)) return -ENOMEM;
    return mm_remap(mm, old, oldlen, newlen, flags & MREMAP_MAYMOVE);
}
