/**
 * @file shm.c
 * @brief System V shared memory: shmget, shmat, shmdt and shmctl (see shm.h).
 *
 * Locking: g_mutex (sleeping) is held by every call that looks at or changes the table, so a segment found under it stays.
 * g_lock (spinlock) guards the list and the attach counts, which the address space code changes under its own lock; nothing
 * takes an address space lock while it holds g_lock.
 */
#include "../cpu/syscall_internal.h"
#include <kernel/cpu/linux_abi.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/mapcache.h>
#include <kernel/memory/shm.h>
#include <kernel/sync/mutex.h>
#include <kernel/lib/string.h>

#define IPC_CREAT   01000
#define IPC_EXCL    02000
#define IPC_RMID    0
#define IPC_SET     1
#define IPC_STAT    2
#define IPC_INFO    3
#define SHM_LOCK    11
#define SHM_UNLOCK  12
#define SHM_STAT    13
#define SHM_INFO    14
#define SHM_RDONLY  010000
#define SHM_RND     020000
#define SHM_REMAP   040000
#define SHM_EXEC    0100000
#define SHM_DEST    01000                   /* mode: removed, waiting for the last detach */
#define SHM_LOCKED  02000

#define SHMMNI      4096
#define SHM_MAX     (MM_MMAP_LIMIT - MM_MMAP_BASE)
#define SIZE_LIMIT  (UINT64_MAX - (1ull << 24))     /* Linux's default shmmax */
#define SEQ_SHIFT   15                      /* id = slot + (sequence number << 15), as on Linux */
#define SEQ_MAX     0xFFFF

struct shmid64 {                            /* struct shmid64_ds */
    int32_t  key;
    uint32_t uid, gid, cuid, cgid, mode;
    uint16_t seq, pad;
    uint64_t unused1, unused2;
    uint64_t size;
    int64_t  atime, dtime, ctime;
    int32_t  cpid, lpid;
    uint64_t nattch, unused4, unused5;
};
_Static_assert(sizeof(struct shmid64) == 112, "struct shmid64_ds");

struct seg {
    struct seg *next;                       /* by slot, ascending */
    uint32_t slot;
    file_t *file;
    struct shmid64 ds;                      /* nattch counts VMAs */
};

static mutex_t g_mutex;
static spinlock_t g_lock;
static struct seg *g_segs;
static uint32_t g_count, g_seq, g_names;
static bool g_reap;

static int64_t now_s(void) { return (int64_t)(clock_realtime_ns() / 1000000000u); }
static int32_t own_pid(void) { pcb_t *p = get_current_process(); return p && p->tg ? (int32_t)p->tg->tgid : 0; }
static int id_of(const struct seg *s) { return (int)(s->slot | (uint32_t)s->ds.seq << SEQ_SHIFT); }
static size_t mapped_size(const struct seg *s) { return PAGE_ALIGN_UP(s->ds.size); }

/* ---- hooks ---------------------------------------------------------------------- */

static void count_vma(const struct inode *ino, int d) {
    uintptr_t fl = spinlock_acquire_irqsave(&g_lock);

    for (struct seg *s = g_segs; s; s = s->next) {
        if (s->file->path.dentry->inode != ino) continue;
        s->ds.nattch += (uint64_t)(int64_t)d;
        s->ds.lpid = own_pid();
        if (d > 0) s->ds.atime = now_s();
        else s->ds.dtime = now_s();
        if (!s->ds.nattch && (s->ds.mode & SHM_DEST)) g_reap = true;
        break;
    }
    spinlock_release_irqrestore(&g_lock, fl);
}

void shm_vma_open(const struct inode *ino) { count_vma(ino, 1); }
void shm_vma_close(const struct inode *ino) { count_vma(ino, -1); }

void shm_reap(void) {
    if (!__atomic_load_n(&g_reap, __ATOMIC_ACQUIRE)) return;
    mutex_lock(&g_mutex);
    for (;;) {
        struct seg **pp = &g_segs, *s;
        uintptr_t fl = spinlock_acquire_irqsave(&g_lock);

        g_reap = false;
        while (*pp && ((*pp)->ds.nattch || !((*pp)->ds.mode & SHM_DEST))) pp = &(*pp)->next;
        s = *pp;
        if (s) { *pp = s->next; g_count--; }
        spinlock_release_irqrestore(&g_lock, fl);
        if (!s) break;
        vfs_close(s->file);
        kfree(s);
    }
    mutex_unlock(&g_mutex);
}

/* ---- the table (g_mutex held) ------------------------------------------------------ */

/* Linux ipcperms(): the owner, creator, their groups or everyone, by the mode; CAP_IPC_OWNER passes. */
static bool permitted(const struct seg *s, uint32_t want) {
    const pcb_t *p = get_current_process();
    const struct shmid64 *d = &s->ds;
    uint32_t granted = d->mode;

    want = (want >> 6 | want >> 3 | want) & 7;
    if (p->uid[1] == d->cuid || p->uid[1] == d->uid) granted >>= 6;
    else if (cred_in_group(d->cgid) || cred_in_group(d->gid)) granted >>= 3;
    return !(want & ~granted) || capable(CAP_IPC_OWNER);
}

static struct seg *by_slot(uint32_t slot) {
    struct seg *s = g_segs;
    while (s && s->slot != slot) s = s->next;
    return s;
}

static struct seg *by_id(int id, long *err) {
    struct seg *s = id < 0 ? NULL : by_slot((uint32_t)id & ((1u << SEQ_SHIFT) - 1));

    *err = !s ? -EINVAL : id_of(s) != id ? -EIDRM : 0;
    return *err ? NULL : s;
}

/* A file without a name on /dev/shm, of the size of the whole pages. RLIMIT_FSIZE does not apply to a segment. */
static long backing_file(size_t size, file_t **out) {
    char path[40] = "/dev/shm/SYSV.";
    long rc;

    do {
        uint32_t v = g_names++;
        for (int i = 0; i < 8; i++) path[14 + i] = "0123456789abcdef"[v >> (28 - 4 * i) & 15];
        rc = vfs_open(path, O_CREAT | O_EXCL | O_RDWR, 0600, out);
    } while (rc == -EEXIST);
    if (rc < 0) return rc == -EMFILE || rc == -ENOMEM ? rc : -ENOSPC;
    rc = vfs_unlink_at(NULL, path, false);
    (*out)->path.dentry->inode->mode = S_IFREG | 0666;     /* the segment's own mode decides who may attach */
    if (!rc) rc = (*out)->vnode->fs_driver->truncate((*out)->vnode, (off_t)size);
    if (rc) vfs_close(*out);
    return rc;
}

static long new_segment(int32_t key, size_t size, uint32_t mode) {
    struct seg **pp = &g_segs, *s;
    uint32_t slot = 0;
    long rc;

    if (!size || size > SIZE_LIMIT) return -EINVAL;
    if (size > SHM_MAX) return -ENOMEM;
    if (g_count >= SHMMNI) return -ENOSPC;
    s = kmalloc(sizeof(*s));
    if (!s) return -ENOMEM;
    memset(s, 0, sizeof(*s));
    if ((rc = backing_file(PAGE_ALIGN_UP(size), &s->file)) != 0) { kfree(s); return rc; }
    s->ds = (struct shmid64){ .key = key, .uid = fs_uid(), .gid = fs_gid(), .cuid = fs_uid(), .cgid = fs_gid(), .mode = mode & 0777,
                              .seq = (uint16_t)g_seq, .size = size, .ctime = now_s(), .cpid = own_pid() };
    g_seq = (g_seq + 1) & SEQ_MAX;                          /* a number is not used again soon: an old id is EIDRM */
    uintptr_t fl = spinlock_acquire_irqsave(&g_lock);
    for (; *pp && (*pp)->slot == slot; pp = &(*pp)->next) slot++;       /* the lowest free slot */
    s->slot = slot;
    s->next = *pp;
    *pp = s;
    g_count++;
    spinlock_release_irqrestore(&g_lock, fl);
    return id_of(s);
}

long sc_shmget(int32_t key, size_t size, uint32_t flags) {
    struct seg *s = NULL;
    long rc;

    mutex_lock(&g_mutex);
    if (key) for (s = g_segs; s && s->ds.key != key; s = s->next) { }
    if (!s) rc = !key || (flags & IPC_CREAT) ? new_segment(key, size, flags) : -ENOENT;
    else if ((flags & (IPC_CREAT | IPC_EXCL)) == (IPC_CREAT | IPC_EXCL)) rc = -EEXIST;
    else if (size > s->ds.size) rc = -EINVAL;
    else rc = permitted(s, flags) ? id_of(s) : -EACCES;
    mutex_unlock(&g_mutex);
    return rc;
}

/* ---- attach and detach --------------------------------------------------------------- */

static long attach(struct seg *s, uintptr_t addr, uint32_t flags) {
    mm_struct_t *mm = get_current_process()->mm;
    struct inode *ino = s->file->path.dentry->inode;
    size_t len = mapped_size(s);
    bool rdonly = flags & SHM_RDONLY;
    long at;

    if (!permitted(s, 0444 | (rdonly ? 0 : 0222) | ((flags & SHM_EXEC) ? 0111 : 0))) return -EACCES;
    if (addr && (addr < USER_SPACE_MIN || addr + len < addr || addr + len > USER_SPACE_MAX)) return -EINVAL;
    if (addr && !(flags & SHM_REMAP) && mm_range_mapped(mm, addr, addr + len)) return -EINVAL;
    if (!rlimit_vm_allowed(get_current_process(), len)) return -ENOMEM;
    if ((at = mc_attach(ino, &s->file->path, !rdonly)) != 0) return at;
    struct vm_filemap fm = { ino, 0, mm_intern_name("/SYSV (shared memory)") };
    uint32_t vm = VM_USER | VM_SHARED | VM_FILEMAP | VM_SYSVSHM | VM_READ | (rdonly ? VM_NOMAYWRITE : VM_WRITE) | ((flags & SHM_EXEC) ? VM_EXEC : 0);
    shm_vma_open(ino);                                      /* for the VMA about to be made */
    at = addr ? mm_map_file_fixed(mm, addr, len, vm, &fm) : mm_mmap_file(mm, 0, len, vm, &fm);
    if (at < 0) {
        shm_vma_close(ino);
        mc_map_put(ino);
    }
    return at;
}

long sc_shmat(int id, uintptr_t addr, uint32_t flags) {
    struct seg *s;
    long rc;

    if (addr & (PAGE_SIZE - 1)) {
        if (!(flags & SHM_RND)) return -EINVAL;
        addr &= ~(uintptr_t)(PAGE_SIZE - 1);
    }
    if (!addr && (flags & SHM_REMAP)) return -EINVAL;
    mutex_lock(&g_mutex);
    s = by_id(id, &rc);
    if (s) rc = attach(s, addr, flags);
    mutex_unlock(&g_mutex);
    shm_reap();                                             /* SHM_REMAP may have replaced a last attachment */
    mc_close_unlinked();
    return rc;
}

/* Every VMA left of the attachment that was made at addr: a part of it may have been unmapped or given other rights. */
long sc_shmdt(uintptr_t addr) {
    const struct inode *ino = NULL;
    uintptr_t start;
    size_t len;
    long rc = -EINVAL;

    if (addr & (PAGE_SIZE - 1)) return -EINVAL;
    mutex_lock(&g_mutex);                                   /* no shmat of another thread gets the addresses freed here before the loop ends */
    while (mm_shm_next(get_current_process()->mm, addr, &ino, &start, &len)) {
        rc = remove_vma_range(get_current_process()->mm, start, len);
        if (rc) break;
    }
    mutex_unlock(&g_mutex);
    shm_reap();
    mc_close_unlinked();
    return rc;
}

/* ---- shmctl ----------------------------------------------------------------------------- */

struct shminfo64 { uint64_t max, min, mni, seg, all, unused[4]; };
struct shm_info { int32_t used_ids, pad; uint64_t tot, rss, swp, swap_attempts, swap_successes; };

static long info(int cmd, uintptr_t ubuf) {
    struct shminfo64 lim = { .max = SHM_MAX, .min = 1, .mni = SHMMNI, .seg = SHMMNI, .all = SHM_MAX / PAGE_SIZE };
    struct shm_info use = { .used_ids = (int32_t)g_count };
    uint32_t last = 0;

    for (const struct seg *s = g_segs; s; s = s->next) {
        struct kstat st;
        use.tot += mapped_size(s) / PAGE_SIZE;
        if (vfs_fstat(s->file, &st) == 0) use.rss += (uint64_t)st.st_blocks * 512 / PAGE_SIZE;
        last = s->slot;
    }
    const void *src = cmd == IPC_INFO ? (const void *)&lim : (const void *)&use;
    return copy_to_user((void *)ubuf, src, cmd == IPC_INFO ? sizeof(lim) : sizeof(use)) ? -EFAULT : (long)last;
}

static long control(int id, int cmd, uintptr_t ubuf) {
    const pcb_t *p = get_current_process();
    struct shmid64 ds;
    long rc = 0;
    struct seg *s = cmd == SHM_STAT ? by_slot((uint32_t)id) : by_id(id, &rc);

    if (cmd == IPC_SET && copy_from_user(&ds, (const void *)ubuf, sizeof(ds)) != 0) return -EFAULT;
    if (!s) return rc ? rc : -EINVAL;
    if (cmd == IPC_STAT || cmd == SHM_STAT) {
        if (!permitted(s, 0444)) return -EACCES;
        return copy_to_user((void *)ubuf, &s->ds, sizeof(s->ds)) ? -EFAULT : cmd == SHM_STAT ? id_of(s) : 0;
    }
    bool owner = p->uid[1] == s->ds.uid || p->uid[1] == s->ds.cuid;
    if (cmd == SHM_LOCK || cmd == SHM_UNLOCK) {             /* nothing is ever swapped out: only the mark is kept */
        if (!owner && !capable(CAP_IPC_LOCK)) return -EPERM;
        s->ds.mode = cmd == SHM_LOCK ? s->ds.mode | SHM_LOCKED : s->ds.mode & ~(uint32_t)SHM_LOCKED;
        return 0;
    }
    if (!owner && !capable(CAP_SYS_ADMIN)) return -EPERM;
    if (cmd == IPC_SET) {
        if (ds.uid == UINT32_MAX || ds.gid == UINT32_MAX) return -EINVAL;
        s->ds.uid = ds.uid;
        s->ds.gid = ds.gid;
        s->ds.mode = (s->ds.mode & ~0777u) | (ds.mode & 0777);
        s->ds.ctime = now_s();
        return 0;
    }
    uintptr_t fl = spinlock_acquire_irqsave(&g_lock);       /* IPC_RMID: no longer found by key, freed at the last detach */
    s->ds.key = 0;
    s->ds.mode |= SHM_DEST;
    if (!s->ds.nattch) g_reap = true;
    spinlock_release_irqrestore(&g_lock, fl);
    return 0;
}

long sc_shmctl(int id, int cmd, uintptr_t ubuf) {
    long rc;

    if (id < 0 || cmd < 0) return -EINVAL;
    switch (cmd) {
    case IPC_RMID: case IPC_SET: case IPC_STAT: case IPC_INFO: case SHM_LOCK: case SHM_UNLOCK: case SHM_STAT: case SHM_INFO: break;
    default: return -EINVAL;
    }
    mutex_lock(&g_mutex);
    rc = cmd == IPC_INFO || cmd == SHM_INFO ? info(cmd, ubuf) : control(id, cmd, ubuf);
    mutex_unlock(&g_mutex);
    shm_reap();
    return rc;
}
