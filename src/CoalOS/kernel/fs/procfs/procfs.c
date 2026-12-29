/**
 * @file procfs.c
 * @brief Read-only /proc. Each open renders a small text snapshot.
 */
#include <kernel/debug/racecheck.h>
#include <kernel/debug/schedlat.h>
#include <kernel/fs/procfs.h>
#include <kernel/core/vmgen.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/fs/vfs/cachestat.h>
#include <kernel/fs/vfs/sys_file.h>
#include <kernel/drivers/display/terminal.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/lapic.h>
#include <kernel/cpu/idt.h>
#include <kernel/sync/bkl.h>
#include <kernel/cpu/syscall_fast.h>
#include <kernel/cpu/ipi.h>
#include <kernel/memory/buddy.h>
#include <kernel/memory/frame.h>
#include <kernel/memory/paging.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/process/process.h>
#include <kernel/process/scheduler.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/process/rlimit.h>
#include <kernel/process/stalldump.h>
#include <kernel/lib/string.h>
#include <kernel/core/cmdline.h>
#include <kernel/cpu/linux_abi.h>
#include <libc/stdarg.h>

#define MAX_PIDS 64
#define SNAPSHOT_MAX 1024
#define MAPS_MAX 12288
#define STAT_MAX 4096                   /* a line per CPU */


enum kind { K_ROOT, K_PIDDIR, K_TASKDIR, K_SYSDIR, K_KERNDIR, K_FDDIR, K_MEMINFO, K_UPTIME, K_VERSION, K_MOUNTS, K_INTERRUPTS, K_KCMDLINE, K_STATUS, K_CMDLINE, K_STAT, K_CPUINFO, K_PIDMAX, K_MAPS, K_STALL, K_VMGEN, K_BKLSTAT, K_SCHEDLAT, K_CACHESTAT, K_SYSSTAT, K_CAPLAST, K_NGROUPS };

struct node {
    enum kind kind;
    uint32_t  pid;
    char     *text;                 /* rendered file contents */
    size_t    len;
};

static int pf(char *buf, size_t size, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static int pf(char *buf, size_t size, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = _vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}


/* ---- Rendering ------------------------------------------------------------ */

static size_t text_max(enum kind k) { return k == K_MAPS ? MAPS_MAX : k == K_SYSSTAT || k == K_STATUS ? STAT_MAX : SNAPSHOT_MAX; }

#define USER_HZ_NS 10000000u            /* /proc/stat counts in hundredths of a second */

/* /proc/stat. The time of a task is not divided into user and system time (nor is it in getrusage), so all of it is in
 * the user column; time in interrupts belongs to the task, or the idle time, it interrupted. */
static size_t render_sysstat(char *out) {
    uint64_t busy[MAX_CPUS], idle[MAX_CPUS], tb = 0, ti = 0, intr = 0, now;
    uint32_t ncpu = g_ncpus ? g_ncpus : 1;
    size_t len;

    for (uint32_t c = 0; c < ncpu; c++) {
        uint64_t ns = scheduler_cpu_busy_ns(c, &now);
        busy[c] = ns / USER_HZ_NS;
        idle[c] = now > ns ? (now - ns) / USER_HZ_NS : 0;
        tb += busy[c];
        ti += idle[c];
    }
    len = (size_t)pf(out, STAT_MAX, "cpu  %lu 0 0 %lu 0 0 0 0 0 0\n", (unsigned long)tb, (unsigned long)ti);
    for (uint32_t c = 0; c < ncpu; c++)
        len += (size_t)pf(out + len, STAT_MAX - len, "cpu%u %lu 0 0 %lu 0 0 0 0 0 0\n", c, (unsigned long)busy[c], (unsigned long)idle[c]);
    for (unsigned v = IRQ0_VECTOR; v <= LAPIC_SPURIOUS_VECTOR; v++) intr += irq_count(v);
    return len + (size_t)pf(out + len, STAT_MAX - len, "intr %lu\nctxt %lu\nbtime %lu\nprocesses %u\nprocs_running %u\nprocs_blocked 0\nsoftirq 0 0 0 0 0 0 0 0 0 0 0\n",
                            (unsigned long)intr, (unsigned long)RACE_BENIGN(g_switch_count),
                            (unsigned long)((clock_realtime_ns() - clock_monotonic_ns()) / 1000000000u), RACE_BENIGN(g_forks), scheduler_nr_running());
}

static size_t render(const struct node *n, char *out) {
    proc_info_t pi;
    uint32_t ms = (uint32_t)timer_uptime_ms();
    switch (n->kind) {
    case K_MEMINFO: {
        uint32_t lt = (uint32_t)buddy_total_pages(ZONE_LOW), lf = (uint32_t)(buddy_free_pages_count(ZONE_LOW) + frame_pool_pages(ZONE_LOW));
        uint32_t ht = (uint32_t)buddy_total_pages(ZONE_HIGH), hf = (uint32_t)(buddy_free_pages_count(ZONE_HIGH) + frame_pool_pages(ZONE_HIGH));
        const uint32_t kb = PAGE_SIZE / 1024;
        uint32_t file = (uint32_t)RACE_BENIGN(g_cs_page.count), buf = (uint32_t)RACE_BENIGN(g_cs_buffer.count);
        uint32_t clean = file - (uint32_t)RACE_BENIGN(g_cs_page.dirty) + buf - (uint32_t)RACE_BENIGN(g_cs_buffer.dirty);
        unsigned ks_high, ks_total;

        process_kstack_slots(&ks_high, &ks_total);
        return (size_t)pf(out, SNAPSHOT_MAX,
                          "MemTotal:    %8u kB\nMemFree:     %8u kB\nMemAvailable:%8u kB\n"
                          "Buffers:     %8u kB\nCached:      %8u kB\n"
                          "HighTotal:   %8u kB\nHighFree:    %8u kB\n"
                          "KStackSlots: %8u of %u\n",
                          (lt + ht) * kb, (lf + hf) * kb, (lf + hf + clean) * kb, buf * kb, file * kb, ht * kb, hf * kb, ks_high, ks_total);
    }
    case K_UPTIME:
        return (size_t)pf(out, SNAPSHOT_MAX, "%u.%u%u %u.00\n", ms / 1000, ms / 100 % 10, ms / 10 % 10, ms / 1000);
    case K_VMGEN:
        return vmgen_format(out, SNAPSHOT_MAX);
    case K_VERSION:
        return (size_t)pf(out, SNAPSHOT_MAX, "Coal OS version %s (x86_64)\n", COAL_VERSION);
    case K_MOUNTS: {                                /* Linux format: device mountpoint type options dump pass */
        const char *path, *dev, *fs, *opts;
        size_t len = 0;
        for (unsigned cur = 0; len < SNAPSHOT_MAX && vfs_mount_next(&cur, &path, &dev, &fs, &opts);) {
            const char *type = !strcmp(fs, "fat") ? "vfat" : !strcmp(fs, "procfs") ? "proc" : fs;
            char devname[16];
            pf(devname, sizeof(devname), dev[0] ? "/dev/%s" : "%s", dev[0] ? dev : type);
            len += (size_t)pf(out + len, SNAPSHOT_MAX - len, "%s %s %s rw%s%s 0 0\n", devname, path, type, opts && opts[0] ? "," : "", opts ? opts : "");
        }
        return len < SNAPSHOT_MAX ? len : SNAPSHOT_MAX - 1;
    }
    case K_INTERRUPTS: {                            /* vector, count, source: the PIT is IRQ 0, the APIC timer Local */
        size_t len = 0;
        for (unsigned v = IRQ0_VECTOR; v <= LAPIC_SPURIOUS_VECTOR && len < SNAPSHOT_MAX; v++) {
            const char *name = v == IRQ0_VECTOR ? "timer" : v == IRQ1_VECTOR ? "keyboard" : v == IRQ14_VECTOR ? "ata" :
                               v == LAPIC_TIMER_VECTOR ? "Local timer" : "irq";
            if (irq_count(v) || v == IRQ0_VECTOR || v == LAPIC_TIMER_VECTOR)
                len += (size_t)pf(out + len, SNAPSHOT_MAX - len, "%3u: %10u  %s\n", v, irq_count(v), name);
        }
        return len < SNAPSHOT_MAX ? len : SNAPSHOT_MAX - 1;
    }
    case K_KCMDLINE: {
        size_t len = strlen(cmdline_raw());
        if (len > SNAPSHOT_MAX - 2) len = SNAPSHOT_MAX - 2;
        memcpy(out, cmdline_raw(), len);
        out[len] = '\n';
        return len + 1;
    }
    case K_STATUS:
        if (proc_info_get(n->pid, &pi) < 0) return 0;
        {
            char hits[24], groups[PROC_INFO_GROUPS * 11 + 2] = " ";
            size_t gl = 0;
            for (uint32_t i = 0; i < pi.ngroups; i++) gl += (size_t)pf(groups + gl, sizeof(groups) - gl, "%u ", pi.groups[i]);
            rlimit_hits_text(pi.rl_hits, hits, sizeof(hits));
            return (size_t)pf(out, STAT_MAX,
                              "Name:\t%s\nState:\t%c\nTgid:\t%u\nPid:\t%u\nPPid:\t%u\nThreads:\t%u\nUid:\t%u\t%u\t%u\t%u\nGid:\t%u\t%u\t%u\t%u\nGroups:\t%s\n"
                              "CapInh:\t%016lx\nCapPrm:\t%016lx\nCapEff:\t%016lx\nCapBnd:\t%016lx\nCapAmb:\t%016lx\nNoNewPrivs:\t%u\nRlimitHits:\t%s\n",
                              pi.name, pi.state, pi.tgid, pi.pid, pi.ppid, pi.nthreads, pi.uid[0], pi.uid[1], pi.uid[2], pi.uid[1],
                              pi.gid[0], pi.gid[1], pi.gid[2], pi.gid[1], groups, (unsigned long)pi.caps.inheritable,
                              (unsigned long)pi.caps.permitted, (unsigned long)pi.caps.effective, (unsigned long)pi.caps.bounding,
                              (unsigned long)pi.caps.ambient, pi.no_new_privs, hits);
        }
    case K_STAT:                                    /* fields 1-7 are real; the accounting fields are not tracked and read 0 */
        if (proc_info_get(n->pid, &pi) < 0) return 0;
        {
            size_t len = (size_t)pf(out, SNAPSHOT_MAX, "%u (%s) %c %u %u %u 0", pi.pid, pi.name, pi.state, pi.ppid, pi.pgid, pi.sid);
            for (int f = 8; f <= 52 && len + 2 < SNAPSHOT_MAX; f++) { out[len++] = ' '; out[len++] = '0'; }
            out[len++] = '\n';
            return len;
        }
    case K_CPUINFO: {
        size_t len = 0;

        for (uint32_t c = 0; c < (g_ncpus ? g_ncpus : 1); c++)
            len += (size_t)pf(out + len, SNAPSHOT_MAX - len, "processor\t: %u\nvendor_id\t: Coal\nmodel name\t: Coal virtual CPU\n\n", c);
        return len;
    }
    case K_SYSSTAT: return render_sysstat(out);
    case K_BKLSTAT:
    {
        struct bkl_totals t;
        uint64_t done, back;

        bkl_stat_get(&t);
        syscall_fast_stat(&done, &back);
        return (size_t)pf(out, SNAPSHOT_MAX, "cpus %u\nwall_tsc %lu\nheld_tsc %lu\nwait_tsc %lu\nacquires %lu\ntlb_shootdowns %lu\ntlb_ipis %lu\nresched_ipis %lu\nhalts %lu\ntlb_wait_tsc %lu\ntlb_lazy %lu\nnext_ticket %u\npingpong_wait_rounds %lu\nfast_done %lu\nfast_back %lu\n",
                          g_ncpus, (unsigned long)t.wall, (unsigned long)t.held, (unsigned long)t.wait, (unsigned long)t.acquires,
                          (unsigned long)g_ipi_tlb_requests, (unsigned long)g_ipi_tlb_sent, (unsigned long)g_ipi_resched_sent, (unsigned long)g_bkl_halts, (unsigned long)g_ipi_tlb_wait_tsc, (unsigned long)g_ipi_tlb_lazy,
                          (unsigned)__atomic_load_n(&g_bkl_next, __ATOMIC_RELAXED), (unsigned long)g_bkl_wait_rounds_max, (unsigned long)done, (unsigned long)back);
    }
    case K_CACHESTAT: {                             /* the file system caches, and the disk commands of what they missed */
        const struct { const char *name; const struct cachestat *c; } row[] = {
            { "dentry", &g_cs_dentry }, { "buffer", &g_cs_buffer }, { "page", &g_cs_page } };
        size_t len = (size_t)pf(out, SNAPSHOT_MAX, "cache hits misses evicted count dirty\n");

        for (unsigned i = 0; i < 3; i++)
            len += (size_t)pf(out + len, SNAPSHOT_MAX - len, "%s %lu %lu %lu %lu %lu\n", row[i].name,
                              RACE_BENIGN((unsigned long)row[i].c->hits), RACE_BENIGN((unsigned long)row[i].c->misses),
                              RACE_BENIGN((unsigned long)row[i].c->evicted), RACE_BENIGN((unsigned long)row[i].c->count),
                              RACE_BENIGN((unsigned long)row[i].c->dirty));
        return len + (size_t)pf(out + len, SNAPSHOT_MAX - len, "disk reads %lu sectors %lu writes %lu sectors %lu\n",
                                (unsigned long)g_ds.reads, (unsigned long)g_ds.read_sectors,
                                (unsigned long)g_ds.writes, (unsigned long)g_ds.write_sectors);
    }
    case K_SCHEDLAT:                                /* debug kernel: the longest overdue clock event and where (schedlat.h) */
        return schedlat_format(out, SNAPSHOT_MAX);
    case K_STALL:                                   /* reading it prints every thread's state on the log (hang diagnosis) */
        stall_dump("proc", NULL);
        return 0;
    case K_PIDMAX:
        return (size_t)pf(out, SNAPSHOT_MAX, "32768\n");
    case K_CAPLAST: return (size_t)pf(out, SNAPSHOT_MAX, "%d\n", CAP_LAST_CAP);
    case K_NGROUPS: return (size_t)pf(out, SNAPSHOT_MAX, "%d\n", NGROUPS_MAX);
    case K_MAPS: {                                  /* the calling process's own address space (see open_node) */
        pcb_t *cur = get_current_process();
        return cur && cur->mm ? mm_render_maps(cur->mm, out, MAPS_MAX) : 0;
    }
    case K_CMDLINE:
        if (proc_info_get(n->pid, &pi) < 0) return 0;
        memcpy(out, pi.cmdline, pi.cmdline_len);
        return pi.cmdline_len;
    default:
        return 0;
    }
}

/* ---- Driver --------------------------------------------------------------- */

static void *procfs_mount(const char *device, const char *opts) { return (void *)procfs_mount; }
static int procfs_unmount(void *fs) { return 0; }

static bool parse_pid(const char *s, size_t len, uint32_t *pid) {
    uint32_t v = 0;
    if (len == 0 || len > 9) return false;
    for (size_t i = 0; i < len; i++) {
        if (s[i] < '0' || s[i] > '9') return false;
        v = v * 10 + (uint32_t)(s[i] - '0');
    }
    *pid = v;
    return true;
}

static int open_node(enum kind kind, uint32_t pid, int flags, vnode_t *v) {
    if (flags & O_CREAT) return (flags & O_EXCL) ? -EEXIST : -EACCES;
    if ((flags & O_ACCMODE) != O_RDONLY) return -EACCES;

    struct node *n = kmalloc(sizeof(*n));
    if (!n) return -ENOMEM;
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    n->pid = pid;
    if (kind >= K_MEMINFO) {
        n->text = kmalloc(text_max(kind));
        if (!n->text) { kfree(n); return -ENOMEM; }
        n->len = render(n, n->text);
    }
    v->data = n;
    v->type = kind >= K_MEMINFO ? S_IFREG : S_IFDIR;
    return 0;
}

static int procfs_open(void *fs, const char *path, int flags, mode_t mode, vnode_t *v) {
    const char *c[4] = { NULL, NULL, NULL, NULL };
    size_t cl[4] = { 0, 0, 0, 0 };
    int nc = 0;
    const char *q = path;

    while (*q == '/') q++;
    if (!strcmp(q, "sys")) return open_node(K_SYSDIR, 0, flags, v);
    if (!strcmp(q, "sys/kernel")) return open_node(K_KERNDIR, 0, flags, v);
    if (!strcmp(q, "sys/kernel/pid_max")) return open_node(K_PIDMAX, 0, flags, v);
    if (!strcmp(q, "sys/kernel/cap_last_cap")) return open_node(K_CAPLAST, 0, flags, v);
    if (!strcmp(q, "sys/kernel/ngroups_max")) return open_node(K_NGROUPS, 0, flags, v);
    for (const char *p = path; *p;) {
        while (*p == '/') p++;
        if (!*p) break;
        if (nc == 4) return -ENOENT;
        c[nc] = p;
        while (*p && *p != '/') p++;
        cl[nc] = (size_t)(p - c[nc]);
        nc++;
    }
    enum kind kind = K_ROOT;
    uint32_t pid = 0;
    proc_info_t pi;

    if (nc > 0) {
        if (nc == 1 && cl[0] == 7 && !strncmp(c[0], "cpuinfo", 7)) kind = K_CPUINFO;
        else if (nc == 1 && cl[0] == 9 && !strncmp(c[0], "stalldump", 9)) kind = K_STALL;
        else if (nc == 1 && cl[0] == 7 && !strncmp(c[0], "bklstat", 7)) kind = K_BKLSTAT;
        else if (nc == 1 && cl[0] == 8 && !strncmp(c[0], "schedlat", 8)) kind = K_SCHEDLAT;
        else if (nc == 1 && cl[0] == 9 && !strncmp(c[0], "cachestat", 9)) kind = K_CACHESTAT;
        else if (nc == 1 && cl[0] == 7 && !strncmp(c[0], "meminfo", 7)) kind = K_MEMINFO;
        else if (nc == 1 && cl[0] == 4 && !strncmp(c[0], "stat", 4)) kind = K_SYSSTAT;
        else if (nc == 1 && cl[0] == 6 && !strncmp(c[0], "uptime", 6)) kind = K_UPTIME;
        else if (nc == 1 && cl[0] == 7 && !strncmp(c[0], "version", 7)) kind = K_VERSION;
        else if (nc == 1 && cl[0] == 5 && !strncmp(c[0], "vmgen", 5)) kind = K_VMGEN;
        else if (nc == 1 && cl[0] == 6 && !strncmp(c[0], "mounts", 6)) kind = K_MOUNTS;
        else if (nc == 1 && cl[0] == 10 && !strncmp(c[0], "interrupts", 10)) kind = K_INTERRUPTS;
        else if (nc == 1 && cl[0] == 7 && !strncmp(c[0], "cmdline", 7)) kind = K_KCMDLINE;
        else {
            int leaf = 1;                           /* index of the component after the pid, or of the file in a task directory */
            if (cl[0] == 4 && !strncmp(c[0], "self", 4)) {
                pcb_t *cur = get_current_process();
                if (!cur) return -ENOENT;
                pid = cur->tg->tgid;
            } else if (!parse_pid(c[0], cl[0], &pid)) {
                return -ENOENT;
            }
            if (proc_info_get(pid, &pi) < 0) return -ENOENT;
            kind = K_PIDDIR;
            if (nc >= 2 && cl[1] == 4 && !strncmp(c[1], "task", 4)) {     /* /proc/<pid>/task[/<tid>[/file]] */
                uint32_t tids[MAX_PIDS], tid = 0;
                kind = K_TASKDIR;
                if (nc >= 3) {
                    int cnt = proc_info_tasks(pid, tids, MAX_PIDS), i = 0;
                    if (!parse_pid(c[2], cl[2], &tid)) return -ENOENT;
                    while (i < cnt && tids[i] != tid) i++;
                    if (i == cnt) return -ENOENT;
                    pid = tid;
                    kind = K_PIDDIR;
                    leaf = 3;
                }
            }
            if (nc == leaf + 1 && kind == K_PIDDIR && cl[leaf] == 2 && !strncmp(c[leaf], "fd", 2)) {   /* only the caller's own */
                pcb_t *cur = get_current_process();
                if (!cur || cur->tg->tgid != pi.tgid) return -EACCES;
                kind = K_FDDIR;
            } else if (nc == leaf + 1 && kind == K_PIDDIR) {
                if (cl[leaf] == 6 && !strncmp(c[leaf], "status", 6)) kind = K_STATUS;
                else if (cl[leaf] == 7 && !strncmp(c[leaf], "cmdline", 7)) kind = K_CMDLINE;
                else if (cl[leaf] == 4 && !strncmp(c[leaf], "stat", 4)) kind = K_STAT;
                else if (cl[leaf] == 4 && !strncmp(c[leaf], "maps", 4)) {      /* only the caller's own: another mm may go away under us */
                    pcb_t *cur = get_current_process();
                    if (!cur || cur->tg->tgid != pi.tgid) return -EACCES;
                    kind = K_MAPS;
                }
                else return -ENOENT;
            } else if (nc > leaf + 1 || (nc == leaf + 1 && kind == K_TASKDIR && nc != 2)) {
                return -ENOENT;
            }
        }
    }
    return open_node(kind, pid, flags, v);
}

static int procfs_close(vnode_t *v) {
    struct node *n = v->data;
    kfree(n->text);
    kfree(n);
    return 0;
}

static ssize_t procfs_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    struct node *n = v->data;
    if ((size_t)pos >= n->len) return 0;
    if (len > n->len - (size_t)pos) len = n->len - (size_t)pos;
    memcpy(buf, n->text + pos, len);
    return (ssize_t)len;
}

static int procfs_readdir(vnode_t *v, off_t *pos, struct vfs_dirent *out) {
    static const char *const root_names[] = { "meminfo", "uptime", "version", "vmgen", "mounts", "interrupts", "cmdline", "cpuinfo", "bklstat", "cachestat", "stat", "self", "sys" };
    static const char *const pid_names[] = { "status", "cmdline", "stat", "maps", "task", "fd" };
    struct node *n = v->data;
    uint32_t i = (uint32_t)*pos;
    out->type = DT_DIR;
    out->ino = 1;

    if (i < 2) {
        strcpy(out->name, i == 0 ? "." : "..");
    } else if (n->kind == K_TASKDIR) {
        uint32_t tids[MAX_PIDS];
        int cnt = proc_info_tasks(n->pid, tids, MAX_PIDS);
        if (cnt < 0 || (int)(i - 2) >= cnt) return 0;
        pf(out->name, sizeof(out->name), "%u", tids[i - 2]);
        out->ino = 1000 + tids[i - 2];
    } else if (n->kind == K_SYSDIR || n->kind == K_KERNDIR) {
        static const char *const kern_names[] = { "pid_max", "cap_last_cap", "ngroups_max" };
        if (i - 2 >= (n->kind == K_SYSDIR ? 1u : 3u)) return 0;
        strcpy(out->name, n->kind == K_SYSDIR ? "kernel" : kern_names[i - 2]);
        out->type = n->kind == K_SYSDIR ? DT_DIR : DT_REG;
        out->ino = 200 + n->kind + 10 * i;
    } else if (n->kind == K_FDDIR) {
        int fds[256];
        unsigned cnt = sys_fd_list(fds, 256);
        if (i - 2 >= cnt) return 0;
        pf(out->name, sizeof(out->name), "%d", fds[i - 2]);
        out->type = DT_LNK;
        out->ino = 3000 + (uint32_t)fds[i - 2];
    } else if (n->kind == K_PIDDIR) {
        if (i - 2 >= 6) return 0;
        strcpy(out->name, pid_names[i - 2]);
        out->type = i - 2 >= 4 ? DT_DIR : DT_REG;
        out->ino = 100 + i;
    } else if (i - 2 < 11) {                          /* the files; self and sys resolve but are not listed */
        strcpy(out->name, root_names[i - 2]);
        out->type = DT_REG;
        out->ino = 10 + i;
    } else {
        uint32_t pids[MAX_PIDS];
        uint32_t k = i - 13;
        int cnt = proc_info_list(pids, MAX_PIDS);
        if ((int)k >= cnt) return 0;
        pf(out->name, sizeof(out->name), "%u", pids[k]);
        out->ino = 1000 + pids[k];
    }
    (*pos)++;
    return 1;
}

static int procfs_getattr(vnode_t *v, struct kstat *st) {
    struct node *n = v->data;
    bool dir = n->kind < K_MEMINFO;
    st->st_mode = dir ? S_IFDIR | 0555 : S_IFREG | 0444;
    st->st_nlink = dir ? 2 : 1;
    st->st_size = (int64_t)n->len;
    st->st_blksize = 1024;
    st->st_ino = n->kind == K_ROOT ? 1 : 10 + n->kind + ((uint64_t)n->pid << 8);
    st->st_atime = st->st_mtime = st->st_ctime = vfs_time();
    return 0;
}

static vfs_driver_t procfs_driver = {
    .fs_name = "procfs",
    .magic = 0x9fa0,                                /* PROC_SUPER_MAGIC */
    .sb_flags = SB_PERMISSIVE | SB_NOCACHE,
    .mount = procfs_mount,
    .unmount = procfs_unmount,
    .open = procfs_open,
    .close = procfs_close,
    .read = procfs_read,
    .readdir = procfs_readdir,
    .getattr = procfs_getattr,
};

/* What /proc/<pid>/fd/N points to: the path of a file, or pipe:[n], socket:[n], anon_inode:[kind] for the rest. */
static long fd_link(uint32_t pid, const char *num, char *buf, size_t size) {
    pcb_t *cur = get_current_process();
    uint32_t fd;
    char *tmp;
    int len;

    if (!cur || cur->tg->tgid != pid) return -EACCES;                /* another process's table may change under us */
    if (!parse_pid(num, strlen(num), &fd)) return -ENOENT;
    sys_file_t *sf = sys_file_get((int)fd);
    if (!sf) return -ENOENT;
    if (!(tmp = kmalloc(PATH_MAX_SYS))) { sys_file_put(sf); return -ENOMEM; }
    file_t *f = sf->vfs_file;
    if (f->path.dentry && d_path(&f->path, tmp, PATH_MAX_SYS) >= 0) {
        len = (int)strlen(tmp);
    } else {
        const char *drv = f->vnode->fs_driver && f->vnode->fs_driver->fs_name ? f->vnode->fs_driver->fs_name : "file";
        unsigned long ino = (unsigned long)vfs_anon_ino(f->vnode);
        if (!strcmp(drv, "pipefs")) len = pf(tmp, PATH_MAX_SYS, "pipe:[%lu]", ino);
        else if (!strcmp(drv, "sockfs") || !strcmp(drv, "unixfs") || !strcmp(drv, "socket")) len = pf(tmp, PATH_MAX_SYS, "socket:[%lu]", ino);
        else len = pf(tmp, PATH_MAX_SYS, "anon_inode:[%s]", drv);
    }
    sys_file_put(sf);
    if (len < 0) { kfree(tmp); return -ENOENT; }
    if ((size_t)len > size) len = (int)size;
    memcpy(buf, tmp, (size_t)len);
    kfree(tmp);
    return len;
}

long procfs_readlink(const char *path, char *buf, size_t size) {
    uint32_t pid = 0;
    const char *p = path;
    proc_info_t pi;

    if (strncmp(p, "/proc/", 6)) return -ENOENT;
    p += 6;
    if (!strncmp(p, "self/", 5)) {
        pcb_t *cur = get_current_process();
        if (!cur) return -ENOENT;
        pid = cur->tg->tgid;
        p += 5;
    } else {
        size_t n = 0;
        while (p[n] >= '0' && p[n] <= '9') n++;
        if (!parse_pid(p, n, &pid) || p[n] != '/') return -ENOENT;
        p += n + 1;
    }
    if (!strncmp(p, "fd/", 3)) return fd_link(pid, p + 3, buf, size);
    if (strcmp(p, "exe")) return -ENOENT;
    if (proc_info_get(pid, &pi) < 0 || !pi.exe[0]) return -ENOENT;
    size_t len = strlen(pi.exe);
    if (len > size) len = size;
    memcpy(buf, pi.exe, len);
    return (long)len;
}

int procfs_init(void) { return vfs_register_driver(&procfs_driver); }

bool procfs_fd_name(const char *name, int *fd) {
    static const struct { const char *n; int fd; } fixed[] = { { "/dev/stdin", 0 }, { "/dev/stdout", 1 }, { "/dev/stderr", 2 } };
    const char *p = NULL;
    uint32_t v;

    for (unsigned i = 0; i < sizeof fixed / sizeof *fixed; i++)
        if (!strcmp(name, fixed[i].n)) { *fd = fixed[i].fd; return true; }
    if (!strncmp(name, "/dev/fd/", 8)) {
        p = name + 8;
    } else if (!strncmp(name, "/proc/self/fd/", 14)) {
        p = name + 14;
    } else if (!strncmp(name, "/proc/", 6)) {
        pcb_t *cur = get_current_process();
        size_t n = 0;
        uint32_t pid;

        while (name[6 + n] >= '0' && name[6 + n] <= '9') n++;
        if (cur && parse_pid(name + 6, n, &pid) && pid == cur->tg->tgid && !strncmp(name + 6 + n, "/fd/", 4)) p = name + 6 + n + 4;
    }
    if (!p || !parse_pid(p, strlen(p), &v) || v > 0x7fffffff) return false;
    *fd = (int)v;
    return true;
}

long procfs_fd_reopen(int fd, uint32_t flags, uint32_t mode) {
    sys_file_t *sf = sys_file_get(fd);
    char *path = kmalloc(PATH_MAX_SYS);
    bool by_path;
    file_t *f;
    long rc;

    if (!path) return -ENOMEM;
    if (!sf) { kfree(path); return -ENOENT; }
    by_path = sf->vfs_file->path.dentry && d_path(&sf->vfs_file->path, path, PATH_MAX_SYS) >= 0;
    sys_file_put(sf);
    if (!by_path) { kfree(path); return sys_dupfd(fd, 0, (flags & O_CLOEXEC) != 0); }
    rc = vfs_open_at(NULL, path, (int)(flags & ~(uint32_t)O_CLOEXEC), mode & 07777, &f);
    kfree(path);
    return rc ? rc : sys_install_file(f, 0, (flags & O_CLOEXEC) != 0);
}

void procfs_follow_exe(char *path, size_t size) {
    size_t len = strlen(path);
    proc_info_t pi;                                     /* exe is as long as what readlink can give */

    if (len < 5 || strcmp(path + len - 4, "/exe")) return;
    long n = procfs_readlink(path, pi.exe, sizeof(pi.exe) - 1);
    if (n <= 0 || (size_t)n >= size) return;
    memcpy(path, pi.exe, (size_t)n);
    path[n] = '\0';
}
