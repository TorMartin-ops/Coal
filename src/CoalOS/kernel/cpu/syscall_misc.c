/**
 * @file syscall_misc.c
 * @brief Time, identity, arch_prctl, random, sysinfo, reboot and syslog system calls.
 */

#include <kernel/drivers/display/serial.h>
#include <kernel/core/acpi.h>
#include <kernel/core/cmdline.h>
#include "syscall_internal.h"
#include <kernel/sync/spinlock.h>
#include <kernel/cpu/percpu.h>
#include <kernel/memory/buddy.h>
#include <kernel/lib/random.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/drivers/timer/pit.h>
#include <kernel/drivers/timer/rtc.h>
#include <kernel/process/scheduler.h>
#include <kernel/drivers/wait.h>
#include <kernel/lib/port_io.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>
#include <kernel/core/log.h>
#include <kernel/process/stalldump.h>
#include <kernel/debug/racecheck.h>

#define NSEC_PER_SEC 1000000000ull
#define SLEEP_CHUNK_S 1000000u          /* 10^9 ms still fits the tick compare */

#define ARCH_SET_GS 0x1001
#define ARCH_SET_FS 0x1002
#define ARCH_GET_FS 0x1003
#define ARCH_GET_GS 0x1004

//============================================================================
// Time: see clock.h
//============================================================================

long sc_time(uintptr_t tloc) {
    int64_t s = clock_realtime_ns() / NSEC_PER_SEC;

    if (tloc && copy_to_user((void *)tloc, &s, sizeof(s)) != 0) return -EFAULT;
    return s;
}

long sc_gettimeofday(uintptr_t tv, uintptr_t tz) {
    static const int32_t utc[2];

    if (tz && copy_to_user((void *)tz, utc, sizeof(utc)) != 0) return -EFAULT;      /* the zone is UTC */
    if (!tv) return 0;
    uint64_t ns = clock_realtime_ns();
    struct linux_timeval t = { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC / 1000 };
    return copy_to_user((void *)tv, &t, sizeof(t)) ? -EFAULT : 0;
}

#define CLOCK_MONOTONIC_RAW     4
#define CLOCK_REALTIME_COARSE   5
#define CLOCK_MONOTONIC_COARSE  6
#define CLOCK_BOOTTIME          7
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3

/* One clock source: monotonic time is also the time since boot and has no slewing, so those ids share it. */
static bool clock_read(uint32_t clk, uint64_t *ns) {
    pcb_t *p = get_current_process();

    if (clk == CLOCK_PROCESS_CPUTIME_ID || clk == CLOCK_THREAD_CPUTIME_ID) scheduler_charge_current();
    switch (clk) {
    case CLOCK_REALTIME: case CLOCK_REALTIME_COARSE: *ns = clock_realtime_ns(); return true;
    case CLOCK_MONOTONIC: case CLOCK_MONOTONIC_RAW: case CLOCK_MONOTONIC_COARSE: case CLOCK_BOOTTIME:
        *ns = clock_monotonic_ns();
        return true;
    case CLOCK_PROCESS_CPUTIME_ID: *ns = rlimit_cpu_ns(p->tg); return true;
    case CLOCK_THREAD_CPUTIME_ID: *ns = RACE_BENIGN(p->cpu_ns); return true;     /* one load of the thread's own count: whole, as of some instant of the call */
    default: return false;
    }
}

long sc_clock_gettime(uint32_t clk, uintptr_t uts) {
    uint64_t ns;

    if (!clock_read(clk, &ns)) return -EINVAL;
    struct linux_timespec ts = { ns / NSEC_PER_SEC, ns % NSEC_PER_SEC };
    return copy_to_user((void *)uts, &ts, sizeof(ts)) ? -EFAULT : 0;
}

long sc_clock_getres(uint32_t clk, uintptr_t uts) {
    bool coarse = clk == CLOCK_REALTIME_COARSE || clk == CLOCK_MONOTONIC_COARSE;
    struct linux_timespec ts = { 0, coarse ? 1000000 : 1 };
    uint64_t ns;

    if (!clock_read(clk, &ns)) return -EINVAL;
    return uts && copy_to_user((void *)uts, &ts, sizeof(ts)) ? -EFAULT : 0;
}

static drv_waitq_t sleep_queue;

/* Sleeps until req has passed on the monotonic clock. Only a signal that needs handling ends it early (-EINTR, the time left
 * in *urem): a wake-up without one (a signal another thread takes, one that is ignored) sleeps again until the deadline. Ending
 * there instead made sleep(200) return after milliseconds while siblings forked (thr_uaccess's watchdog dumped healthy runs). */
static long sleep_for(struct linux_timespec req, uintptr_t urem) {
    uint64_t now = clock_monotonic_ns(), deadline, left;
    long rc = 0;

    if (!req.tv_sec && !req.tv_nsec) {
        yield();
        return 0;
    }
    if ((uint64_t)req.tv_sec >= (UINT64_MAX - now) / NSEC_PER_SEC) deadline = UINT64_MAX;         /* "forever" */
    else deadline = now + (uint64_t)req.tv_sec * NSEC_PER_SEC + (uint64_t)req.tv_nsec;
    while (!rc && (now = clock_monotonic_ns()) < deadline) {
        uint64_t ms = (deadline - now + 999999u) / 1000000u;     /* whole milliseconds, rounded up: never short */
        uintptr_t flags = local_irq_save();

        rc = drv_wait_timeout(&sleep_queue, ms > (uint64_t)SLEEP_CHUNK_S * 1000u ? SLEEP_CHUNK_S * 1000u : (uint32_t)ms);
        local_irq_restore(flags);
    }
    if (urem) {
        now = clock_monotonic_ns();
        left = rc && now < deadline ? deadline - now : 0;
        struct linux_timespec rem = { (int64_t)(left / NSEC_PER_SEC), (int64_t)(left % NSEC_PER_SEC) };
        if (copy_to_user((void *)urem, &rem, sizeof(rem)) != 0) return -EFAULT;
    }
    return rc;
}

static long read_timespec(uintptr_t uts, struct linux_timespec *ts) {
    if (copy_from_user(ts, (const void *)uts, sizeof(*ts)) != 0) return -EFAULT;
    return ts->tv_sec < 0 || ts->tv_nsec < 0 || (uint64_t)ts->tv_nsec >= NSEC_PER_SEC ? -EINVAL : 0;
}

long sc_nanosleep(uintptr_t ureq, uintptr_t urem) {
    struct linux_timespec req;
    long rc = read_timespec(ureq, &req);

    return rc ? rc : sleep_for(req, urem);
}

#define TIMER_ABSTIME 1

long sc_clock_nanosleep(uint32_t clk, uint32_t flags, uintptr_t ureq, uintptr_t urem) {
    struct linux_timespec req;
    long rc = read_timespec(ureq, &req);

    if (clk != CLOCK_REALTIME && clk != CLOCK_MONOTONIC && clk != CLOCK_BOOTTIME) return -EINVAL;
    if (rc) return rc;
    if (flags & TIMER_ABSTIME) {
        int64_t now = (int64_t)(clk == CLOCK_REALTIME ? clock_realtime_ns() : clock_monotonic_ns());
        int64_t abs_ns, left;

        if (__builtin_mul_overflow(req.tv_sec, (int64_t)NSEC_PER_SEC, &abs_ns) ||
            __builtin_add_overflow(abs_ns, req.tv_nsec, &abs_ns)) abs_ns = INT64_MAX;       /* saturate: sleep "forever" */
        left = abs_ns - now;
        if (left <= 0) return 0;
        req = (struct linux_timespec){ left / (int64_t)NSEC_PER_SEC, left % (int64_t)NSEC_PER_SEC };
        urem = 0;                                       /* an absolute sleep reports no remainder */
    }
    return sleep_for(req, urem);
}

//============================================================================
// Identity
//============================================================================

long sc_uname(uintptr_t ubuf) {
    struct linux_utsname u;

    memset(&u, 0, sizeof(u));
    strcpy(u.sysname, "Coal");
    strcpy(u.nodename, "coal");
    strcpy(u.release, COAL_VERSION);
    strcpy(u.version, "#1");
    strcpy(u.machine, "x86_64");
    return copy_to_user((void *)ubuf, &u, sizeof(u)) ? -EFAULT : 0;
}

/* Credentials are kept and reported but not enforced: the file system has no owners or modes. */
#define NOID ((uint32_t)-1)

long sc_getuid(void)  { return get_current_process()->uid[0]; }
long sc_geteuid(void) { return get_current_process()->uid[1]; }
long sc_getgid(void)  { return get_current_process()->gid[0]; }
long sc_getegid(void) { return get_current_process()->gid[1]; }

static bool is_one_of(const uint32_t id[3], uint32_t x) { return x == id[0] || x == id[1] || x == id[2]; }

/* setuid/setgid: a privileged caller sets all three, others only the effective id to the real or saved one. */
static long set_one(uint32_t id[3], uint32_t x, bool priv) {
    if (priv) id[0] = id[1] = id[2] = x;
    else if (x == id[0] || x == id[2]) id[1] = x;
    else return -EPERM;
    return 0;
}

static long set_re(uint32_t id[3], uint32_t r, uint32_t e, bool priv) {
    uint32_t old_r = id[0];

    if (!priv && ((r != NOID && r != id[0] && r != id[1]) || (e != NOID && !is_one_of(id, e)))) return -EPERM;
    if (r != NOID) id[0] = r;
    if (e != NOID) id[1] = e;
    if (r != NOID || (e != NOID && e != old_r)) id[2] = id[1];
    return 0;
}

static long set_res(uint32_t id[3], uint32_t r, uint32_t e, uint32_t s, bool priv) {
    uint32_t n[3] = {r, e, s};

    for (int i = 0; i < 3 && !priv; i++)
        if (n[i] != NOID && !is_one_of(id, n[i])) return -EPERM;
    for (int i = 0; i < 3; i++)
        if (n[i] != NOID) id[i] = n[i];
    return 0;
}

/* What a change of the uids does to the capability sets follows it. */
static long uids_set(long rc, pcb_t *p, const uint32_t old[3]) {
    if (!rc) cred_uids_changed(p, old);
    return rc;
}
#define SET_UIDS(set, ...) \
    pcb_t *p = get_current_process(); \
    uint32_t old[3] = { p->uid[0], p->uid[1], p->uid[2] }; \
    return uids_set(set(p->uid, __VA_ARGS__, cred_capable(p, CAP_SETUID)), p, old)

long sc_setuid(uint32_t u)  { SET_UIDS(set_one, u); }
long sc_setreuid(uint32_t r, uint32_t e) { SET_UIDS(set_re, r, e); }
long sc_setresuid(uint32_t r, uint32_t e, uint32_t s) { SET_UIDS(set_res, r, e, s); }
long sc_setgid(uint32_t g)  { return set_one(get_current_process()->gid, g, capable(CAP_SETGID)); }
long sc_setregid(uint32_t r, uint32_t e) { return set_re(get_current_process()->gid, r, e, capable(CAP_SETGID)); }
long sc_setresgid(uint32_t r, uint32_t e, uint32_t s) { return set_res(get_current_process()->gid, r, e, s, capable(CAP_SETGID)); }

static long get_res(const uint32_t id[3], uintptr_t r, uintptr_t e, uintptr_t s) {
    const uintptr_t dst[3] = {r, e, s};

    for (int i = 0; i < 3; i++)
        if (copy_to_user((void *)dst[i], &id[i], sizeof(uint32_t))) return -EFAULT;
    return 0;
}

long sc_getresuid(uintptr_t r, uintptr_t e, uintptr_t s) { return get_res(get_current_process()->uid, r, e, s); }
long sc_getresgid(uintptr_t r, uintptr_t e, uintptr_t s) { return get_res(get_current_process()->gid, r, e, s); }

//============================================================================
// Thread pointer, thread id, random bytes, memory totals
//============================================================================

/* The user FS and GS bases live in the CPU (MSRs) while the task runs and in the process while it does not; a task
 * switch moves them from one to the other. A switch between the read of the CPU's values, the store into the process
 * and the write back would save the old MSR value over the new one, so the whole update runs with interrupts off. */
long sc_arch_prctl(int code, uintptr_t addr) {
    pcb_t *p = get_current_process();
    uint64_t fs, gs;
    uintptr_t flags;

    if ((code == ARCH_SET_FS || code == ARCH_SET_GS) && addr >= USER_SPACE_MAX) return -EPERM;   /* only canonical user addresses */
    if (code != ARCH_SET_FS && code != ARCH_SET_GS && code != ARCH_GET_FS && code != ARCH_GET_GS) return -EINVAL;
    flags = local_irq_save();
    cpu_get_user_bases(&fs, &gs);
    if (code == ARCH_SET_FS) fs = addr;
    else if (code == ARCH_SET_GS) gs = addr;
    cpu_set_user_bases(fs, gs);
    p->fs_base = fs;
    p->gs_base = gs;
    local_irq_restore(flags);
    if (code == ARCH_GET_FS) return copy_to_user((void *)addr, &fs, sizeof(fs)) ? -EFAULT : 0;
    if (code == ARCH_GET_GS) return copy_to_user((void *)addr, &gs, sizeof(gs)) ? -EFAULT : 0;
    return 0;
}

long sc_set_tid_address(uintptr_t ptr) {
    pcb_t *p = get_current_process();

    p->clear_child_tid = ptr;
    return p->pid;
}

#define ROBUST_HEAD_SIZE 24

long sc_set_robust_list(uintptr_t head, size_t len) {
    if (len != ROBUST_HEAD_SIZE) return -EINVAL;
    get_current_process()->robust_list = head;
    return 0;
}

long sc_get_robust_list(int32_t tid, uintptr_t uhead, uintptr_t ulen) {
    uintptr_t head = 0;
    size_t len = ROBUST_HEAD_SIZE;
    long rc = 0;

    uintptr_t fl = tasklist_lock();
    pcb_t *t = tid ? process_find((uint32_t)tid) : get_current_process();
    if (t) head = t->robust_list; else rc = -ESRCH;
    tasklist_unlock(fl);
    if (rc) return rc;
    if (copy_to_user((void *)uhead, &head, sizeof(head)) != 0 || copy_to_user((void *)ulen, &len, sizeof(len)) != 0) return -EFAULT;
    return 0;
}

long sc_getrandom(uintptr_t ubuf, size_t len, uint32_t flags) {
    uint8_t kbuf[256];
    size_t done = 0;

    if (flags & ~3u) return -EINVAL;
    if (len > 0x7ffff000) len = 0x7ffff000;
    while (done < len) {
        size_t n = len - done < sizeof(kbuf) ? len - done : sizeof(kbuf);
        random_bytes(kbuf, n);
        if (copy_to_user((char *)ubuf + done, kbuf, n) != 0) return done ? (long)done : -EFAULT;
        done += n;
        if (!(done & 0xfff) && done < len) {            /* a huge request must neither starve others nor ignore a signal */
            if (signal_pending()) return (long)done;
            yield();
        }
    }
    return done;
}

long sc_sysinfo(uintptr_t uinfo) {
    struct {
        int64_t uptime;
        uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
        uint16_t procs, pad;
        uint32_t pad2;
        uint64_t totalhigh, freehigh;
        uint32_t mem_unit;
        char pad3[20 - 2 * sizeof(long) - sizeof(int)];
    } si = { 0 };
    unsigned nproc = 0;

    uintptr_t fl = tasklist_lock();
    for (tgroup_t *g = tg_all(); g; g = g->all_next) nproc += !g->zombie;
    tasklist_unlock(fl);
    si.uptime = clock_monotonic_ns() / NSEC_PER_SEC;
    si.totalram = (buddy_total_pages(ZONE_LOW) + buddy_total_pages(ZONE_HIGH)) * PAGE_SIZE;
    si.freeram = (buddy_free_pages_count(ZONE_LOW) + buddy_free_pages_count(ZONE_HIGH)) * PAGE_SIZE;
    si.procs = nproc;
    si.mem_unit = 1;
    return copy_to_user((void *)uinfo, &si, sizeof(si)) ? -EFAULT : 0;
}

//============================================================================
// reboot, syslog
//============================================================================

/* chroot, settimeofday, clock_settime, sethostname and setdomainname are not implemented. The privilege check still
 * comes first, so an unprivileged caller gets the answer Linux gives (EPERM) and root learns the truth. */
long sc_root_only(void) {
    return capable(CAP_SYS_ADMIN) ? -ENOSYS : -EPERM;
}

enum { DEBUG_CONSOLE_PORT = 0xE9, RESULT_LINE_MAX = 97 };

long sc_reboot(uint32_t magic1, uint32_t magic2, uint32_t cmd, uintptr_t arg) {
    (void)magic2;
    if (!capable(CAP_SYS_BOOT)) return -EPERM;       /* the capability is checked before the arguments */
    if (magic1 != LINUX_REBOOT_MAGIC1) return -EINVAL;

    switch (cmd) {
    case LINUX_REBOOT_CMD_POWER_OFF:
    case LINUX_REBOOT_CMD_HALT:
        vfs_shutdown();
        racecheck_summary();
        serial_flush();                 /* what write() accepted on ttyS0/ttyS1 (init's result line) leaves the UART first */
        acpi_power_off();               /* ACPI S5 from the FADT/DSDT, then the fixed QEMU/Bochs/VirtualBox ports */
    case LINUX_REBOOT_CMD_RESTART:
        vfs_shutdown();
        serial_flush();
        acpi_reboot();                  /* FADT reset register, 0xCF9, keyboard controller, triple fault */
    case COAL_REBOOT_CMD_STALL_DUMP:
        stall_dump("requested", NULL);
        return 0;
    case COAL_REBOOT_CMD_PINGPONG:
        return scheduler_pingpong_test(magic2);
    case COAL_REBOOT_CMD_CPUCHECK:
        return scheduler_cpucheck_test(magic2);
    case COAL_REBOOT_CMD_RESULT_KEY:            /* being root is not enough: a test is root too */
        if (get_current_process()->tg->tgid != 1) return -EPERM;
        return copy_to_user((void *)arg, cmdline_key(), CMDLINE_KEY_MAX) ? -EFAULT : 0;
    case COAL_REBOOT_CMD_RESULT: {              /* QEMU's debug console: no program has a way to it, as every one has to the serial ports */
        char line[RESULT_LINE_MAX] = "";
        if (get_current_process()->tg->tgid != 1) return -EPERM;
        if (copy_from_user(line, (const void *)arg, sizeof(line) - 1)) return -EFAULT;
        for (const char *p = line; *p; p++) outb(DEBUG_CONSOLE_PORT, (uint8_t)*p);
        return 0;
    }
    case COAL_REBOOT_CMD_SERIAL_HOLD:
        serial_hold_irqs(magic2 != 0);
        return 0;
#ifdef COAL_DEBUG_KERNEL
    case COAL_REBOOT_CMD_DEADLOCK:
        stall_selftest_deadlock((int)magic2);
        return 0;
    case COAL_REBOOT_CMD_UNLOCK:
        stall_selftest_release();
        return 0;
#endif
    default:
        return -EINVAL;
    }
}

/* The kernel log is for CAP_SYSLOG, as with kernel.dmesg_restrict=1: every action, before the type is looked at. */
long sc_syslog(int type, uintptr_t ubuf, int len) {
    if (!capable(CAP_SYSLOG)) return -EPERM;
    if (type == SYSLOG_ACTION_CLOSE || type == SYSLOG_ACTION_OPEN) return 0;
    if (type == SYSLOG_ACTION_SIZE_BUFFER) return KLOG_RING_SIZE;
    if (type == SYSLOG_ACTION_CLEAR) { klog_ring_clear(); return 0; }
    if (type != SYSLOG_ACTION_READ_ALL && type != SYSLOG_ACTION_READ_CLEAR) return -EINVAL;
    if (len < 0) return -EINVAL;

    size_t size = klog_ring_size();
    if ((size_t)len < size) size = (size_t)len;
    char *kbuf = kmalloc(size ? size : 1);
    if (!kbuf) return -ENOMEM;

    long n = klog_ring_copy(kbuf, size);            /* the most recent bytes */
    if (copy_to_user((void *)ubuf, kbuf, n) != 0) n = -EFAULT;
    kfree(kbuf);
    if (n >= 0 && type == SYSLOG_ACTION_READ_CLEAR) klog_ring_clear();
    return n;
}
