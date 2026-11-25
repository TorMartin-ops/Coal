/**
 * @file event.h
 * @brief eventfd, timerfd, signalfd and epoll: descriptors that are not files (see event.c).
 *
 * The sys_* functions work on the current process's descriptors and return a descriptor or 0 or -errno.
 */
#ifndef KERNEL_FS_VFS_EVENT_H
#define KERNEL_FS_VFS_EVENT_H

#include <kernel/core/types.h>

#define EPOLLIN        0x00000001u
#define EPOLLPRI       0x00000002u
#define EPOLLOUT       0x00000004u
#define EPOLLERR       0x00000008u
#define EPOLLHUP       0x00000010u
#define EPOLLRDNORM    0x00000040u
#define EPOLLWRNORM    0x00000100u
#define EPOLLRDHUP     0x00002000u
#define EPOLLEXCLUSIVE 0x10000000u
#define EPOLLWAKEUP    0x20000000u
#define EPOLLONESHOT   0x40000000u
#define EPOLLET        0x80000000u

#define EPOLL_CTL_ADD  1
#define EPOLL_CTL_DEL  2
#define EPOLL_CTL_MOD  3

/** struct epoll_event: packed on x86_64. */
struct epoll_event { uint32_t events; uint64_t data; } __attribute__((packed));

int sys_eventfd(uint32_t initval, bool semaphore, int oflags);

int sys_timerfd_create(int clockid, int oflags);
/** Arms (value_ns == 0 disarms) the timer; abs: value_ns is a time on the timer's clock. Reports the old setting. */
int sys_timerfd_settime(int fd, bool abs, uint64_t value_ns, uint64_t interval_ns, uint64_t *old_value_ns, uint64_t *old_interval_ns);
int sys_timerfd_gettime(int fd, uint64_t *value_ns, uint64_t *interval_ns);

/** New signalfd for the signals in mask, or (fd >= 0) a new mask for an existing one. */
int sys_signalfd(int fd, uint64_t mask, int oflags);
/** A signal was sent: wakes the readers and pollers of signalfds. */
void signal_fd_notify(void);

int sys_epoll_create(void);
int sys_epoll_ctl(int epfd, int op, int fd, const struct epoll_event *ev);
/** Collects up to max ready events of epfd (edge and one-shot state is updated); the count, or -errno. Does not block. */
int sys_epoll_scan(int epfd, struct epoll_event *out, int max);

#endif
