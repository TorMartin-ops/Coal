/**
 * @file syscall_event.c
 * @brief eventfd, timerfd, signalfd and epoll system calls (the objects are in fs/vfs/event.c).
 */

#include "syscall_internal.h"
#include <kernel/fs/vfs/event.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

#define NSEC          1000000000ull
#define EFD_SEMAPHORE 1
#define FD_NONBLOCK   O_NONBLOCK
#define FD_CLOEXEC_FL LINUX_O_CLOEXEC
#define TFD_TIMER_ABSTIME 1
#define EPOLL_MAX_EVENTS  1024

struct itimerspec { struct linux_timespec interval, value; };

static long finish(long fd, int flags) {
    if (fd >= 0 && (flags & FD_CLOEXEC_FL)) sys_fd_set_cloexec((int)fd, true);
    return fd;
}

long sc_eventfd2(uint32_t initval, uint32_t flags) {
    if (flags & ~(uint32_t)(EFD_SEMAPHORE | FD_NONBLOCK | FD_CLOEXEC_FL)) return -EINVAL;
    return finish(sys_eventfd(initval, flags & EFD_SEMAPHORE, flags & FD_NONBLOCK), (int)flags);
}

long sc_eventfd(uint32_t initval) { return sc_eventfd2(initval, 0); }

long sc_timerfd_create(int clockid, uint32_t flags) {
    if (flags & ~(uint32_t)(FD_NONBLOCK | FD_CLOEXEC_FL)) return -EINVAL;
    return finish(sys_timerfd_create(clockid, flags & FD_NONBLOCK), (int)flags);
}

static uint64_t to_ns(const struct linux_timespec *t) { return (uint64_t)t->tv_sec * NSEC + (uint64_t)t->tv_nsec; }
static struct linux_timespec from_ns(uint64_t ns) { return (struct linux_timespec){ (int64_t)(ns / NSEC), (int64_t)(ns % NSEC) }; }

long sc_timerfd_settime(int fd, uint32_t flags, uintptr_t unew, uintptr_t uold) {
    struct itimerspec in, old;
    uint64_t ov, oi;

    if (flags & ~(uint32_t)TFD_TIMER_ABSTIME) return -EINVAL;
    if (copy_from_user(&in, (const void *)unew, sizeof(in)) != 0) return -EFAULT;
    for (int i = 0; i < 2; i++) {
        const struct linux_timespec *t = i ? &in.value : &in.interval;
        if (t->tv_sec < 0 || t->tv_nsec < 0 || t->tv_nsec >= (int64_t)NSEC) return -EINVAL;
    }
    long rc = sys_timerfd_settime(fd, flags & TFD_TIMER_ABSTIME, to_ns(&in.value), to_ns(&in.interval), &ov, &oi);
    if (rc) return rc;
    old = (struct itimerspec){ from_ns(oi), from_ns(ov) };
    return uold && copy_to_user((void *)uold, &old, sizeof(old)) ? -EFAULT : 0;
}

long sc_timerfd_gettime(int fd, uintptr_t ucur) {
    uint64_t v, i;
    long rc = sys_timerfd_gettime(fd, &v, &i);
    struct itimerspec cur = { from_ns(i), from_ns(v) };

    if (rc) return rc;
    return copy_to_user((void *)ucur, &cur, sizeof(cur)) ? -EFAULT : 0;
}

long sc_signalfd4(int fd, uintptr_t umask, size_t size, uint32_t flags) {
    uint64_t mask;

    if (size != 8 || (flags & ~(uint32_t)(FD_NONBLOCK | FD_CLOEXEC_FL))) return -EINVAL;
    if (copy_from_user(&mask, (const void *)umask, sizeof(mask)) != 0) return -EFAULT;
    long r = sys_signalfd(fd, mask, flags & FD_NONBLOCK);
    return fd >= 0 ? r : finish(r, (int)flags);
}

long sc_signalfd(int fd, uintptr_t umask, size_t size) { return sc_signalfd4(fd, umask, size, 0); }

//============================================================================
// epoll
//============================================================================

long sc_epoll_create1(uint32_t flags) {
    if (flags & ~(uint32_t)FD_CLOEXEC_FL) return -EINVAL;
    return finish(sys_epoll_create(), (int)flags);
}

long sc_epoll_create(int size) { return size <= 0 ? -EINVAL : sc_epoll_create1(0); }

long sc_epoll_ctl(int epfd, int op, int fd, uintptr_t uev) {
    struct epoll_event ev = {0};

    if (op != EPOLL_CTL_DEL && copy_from_user(&ev, (const void *)uev, sizeof(ev)) != 0) return -EFAULT;
    return sys_epoll_ctl(epfd, op, fd, &ev);
}

struct epoll_wait_ctx { int epfd, max; struct epoll_event *out; };

static long epoll_wait_scan(void *arg) {
    struct epoll_wait_ctx *c = arg;

    return sys_epoll_scan(c->epfd, c->out, c->max);
}

static long do_epoll_wait(int epfd, uintptr_t uevents, int max, int32_t timeout_ms) {
    struct epoll_wait_ctx c = { epfd, max, NULL };

    if (max <= 0 || max > EPOLL_MAX_EVENTS) return -EINVAL;
    if (!access_ok(VERIFY_WRITE, (void *)uevents, (size_t)max * sizeof(struct epoll_event))) return -EFAULT;
    if (!(c.out = kmalloc((size_t)max * sizeof(*c.out)))) return -ENOMEM;
    long n = poll_wait(epoll_wait_scan, &c, timeout_ms);
    if (n > 0 && copy_to_user((void *)uevents, c.out, (size_t)n * sizeof(*c.out)) != 0) n = -EFAULT;
    kfree(c.out);
    return n;
}

long sc_epoll_wait(int epfd, uintptr_t uevents, int max, int32_t timeout_ms) { return do_epoll_wait(epfd, uevents, max, timeout_ms); }

long sc_epoll_pwait(int epfd, uintptr_t uevents, int max, int32_t timeout_ms, uintptr_t usig, size_t sigsize) {
    if (usig) {
        long rc = signal_mask_swap(usig, sigsize);
        if (rc) return rc;
    }
    return do_epoll_wait(epfd, uevents, max, timeout_ms);
}

long sc_epoll_pwait2(int epfd, uintptr_t uevents, int max, uintptr_t uts, uintptr_t usig, size_t sigsize) {
    struct linux_timespec ts;
    int32_t timeout = -1;

    if (uts) {
        if (copy_from_user(&ts, (const void *)uts, sizeof(ts)) != 0) return -EFAULT;
        if (ts.tv_sec < 0 || ts.tv_nsec < 0 || ts.tv_nsec >= (int64_t)NSEC) return -EINVAL;
        uint64_t ms = ((uint64_t)ts.tv_sec * NSEC + (uint64_t)ts.tv_nsec + 999999) / 1000000;
        timeout = ms > 0x7fffffff ? -1 : (int32_t)ms;
    }
    return sc_epoll_pwait(epfd, uevents, max, timeout, usig, sigsize);
}
