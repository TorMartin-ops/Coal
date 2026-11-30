/* epoll, eventfd, timerfd, signalfd, futex, ppoll, and the small system calls added with threads. */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define FUTEX_WAIT_PRIVATE          (0 | 128)
#define FUTEX_WAKE_PRIVATE          (1 | 128)
#define FUTEX_CMP_REQUEUE_PRIVATE   (4 | 128)
#define FUTEX_WAKE_OP_PRIVATE       (5 | 128)
#define FUTEX_WAIT_BITSET_PRIVATE   (9 | 128)
#define FUTEX_BITSET_MATCH_ANY      0xffffffffu
#define FUTEX_OP_ADD                1
#define FUTEX_OP_CMP_EQ             0
#define FUTEX_OP(op, oparg, cmp, cmparg) ((((op) & 0xf) << 28) | (((cmp) & 0xf) << 24) | (((oparg) & 0xfff) << 12) | ((cmparg) & 0xfff))

static void test_eventfd(void) {
    int fd = eventfd(0, EFD_NONBLOCK);
    uint64_t v = 5;
    CHECK(fd >= 0);
    CHECK(read(fd, &v, 8) < 0 && errno == EAGAIN);
    v = 3; CHECK(write(fd, &v, 8) == 8);
    v = 4; CHECK(write(fd, &v, 8) == 8);
    CHECK(read(fd, &v, 8) == 8 && v == 7);
    CHECK(read(fd, &v, 4) < 0 && errno == EINVAL);
    v = UINT64_MAX; CHECK(write(fd, &v, 8) < 0 && errno == EINVAL);
    struct pollfd p = { fd, POLLIN | POLLOUT, 0 };
    CHECK(poll(&p, 1, 0) == 1 && p.revents == POLLOUT);
    close(fd);
    fd = eventfd(2, EFD_SEMAPHORE | EFD_NONBLOCK);
    CHECK(read(fd, &v, 8) == 8 && v == 1 && read(fd, &v, 8) == 8 && v == 1 && read(fd, &v, 8) < 0);
    close(fd);
}

static void test_epoll(void) {
    int ep = epoll_create1(EPOLL_CLOEXEC), pp[2], pp2[2];
    struct epoll_event ev = { .events = EPOLLIN }, out[4];
    CHECK(ep >= 0 && pipe(pp) == 0 && pipe(pp2) == 0);
    ev.data.fd = pp[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pp[0], &ev) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pp[0], &ev) < 0 && errno == EEXIST);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ep, &ev) < 0 && errno == EINVAL);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, pp2[0], 0) < 0 && errno == ENOENT);
    CHECK(epoll_wait(ep, out, 4, 0) == 0);
    CHECK(write(pp[1], "ab", 2) == 2);
    CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].data.fd == pp[0] && out[0].events == EPOLLIN);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);              /* level triggered: still ready */
    char c[4];
    CHECK(read(pp[0], c, 2) == 2);
    CHECK(epoll_wait(ep, out, 4, 0) == 0);

    ev.events = EPOLLIN | EPOLLET;                      /* edge triggered: one report per write */
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, pp[0], &ev) == 0);
    CHECK(write(pp[1], "x", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 0);
    CHECK(write(pp[1], "y", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    CHECK(read(pp[0], c, 4) == 2);

    ev.events = EPOLLIN | EPOLLONESHOT;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, pp[0], &ev) == 0);
    CHECK(write(pp[1], "z", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 0);              /* disabled until re-armed */
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, pp[0], &ev) == 0);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    CHECK(read(pp[0], c, 4) == 1);

    ev.events = EPOLLOUT;                               /* writable end, then the reader goes away */
    ev.data.u64 = 0x1122334455667788ull;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pp2[1], &ev) == 0);
    CHECK(epoll_wait(ep, out, 4, 0) == 1 && out[0].events == EPOLLOUT && out[0].data.u64 == 0x1122334455667788ull);
    close(pp2[0]);
    CHECK(epoll_wait(ep, out, 4, 0) == 1 && (out[0].events & EPOLLERR));
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, pp2[1], 0) == 0);

    ev.events = EPOLLIN;                                /* hangup of the writer */
    ev.data.fd = pp[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, pp[0], &ev) == 0);
    close(pp[1]);
    CHECK(epoll_wait(ep, out, 4, 0) == 1 && (out[0].events & EPOLLHUP));

    struct timespec t0, t1;                             /* a timeout with nothing ready */
    epoll_ctl(ep, EPOLL_CTL_DEL, pp[0], 0);
    clock_gettime(CLOCK_MONOTONIC, &t0);
    CHECK(epoll_wait(ep, out, 4, 40) == 0);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    CHECK((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000 >= 39);
    CHECK(epoll_wait(ep, out, 0, 0) < 0 && errno == EINVAL);
    close(ep);
}

static void *delayed_event(void *arg) {
    uint64_t v = 1;
    usleep(20000);
    CHECK(write((int)(long)arg, &v, 8) == 8);
    return 0;
}

/* Edge triggered: a wake-up on some other file must not make a file that was already reported look new. */
static volatile int noise_stop;

static void *noise_thread(void *arg) {
    int *fd = arg;
    char c = 'n', sink[16];

    while (!noise_stop) {                           /* wake-ups all over the system: pipe, eventfd, futex, timer */
        if (write(fd[1], &c, 1) == 1) (void)!read(fd[0], sink, sizeof sink);
        sched_yield();
    }
    return NULL;
}

static void test_epoll_edge_unrelated_wakes(void) {
    int ep = epoll_create1(0), pp[2], other[2], misses = 0, spurious = 0;
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET }, out[4];
    pthread_t t;

    CHECK(ep >= 0 && pipe(pp) == 0 && pipe(other) == 0);
    ev.data.fd = pp[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, pp[0], &ev) == 0);
    noise_stop = 0;
    pthread_create(&t, NULL, noise_thread, other);
    CHECK(write(pp[1], "x", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);          /* the one edge */
    for (int i = 0; i < 3000; i++) {
        if (epoll_wait(ep, out, 4, 0) != 0) spurious++;      /* nothing new happened on pp */
        if ((i & 63) == 0) {
            char c;
            (void)!read(pp[0], &c, 1);
            (void)!write(pp[1], "y", 1);
            if (epoll_wait(ep, out, 4, 0) != 1) misses++;   /* a real new edge must still show */
        }
    }
    noise_stop = 1;
    pthread_join(t, NULL);
    CHECK(spurious == 0 && misses == 0);
}

/* The same for every kind of file: one report per new arrival, none for noise on other files. */
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>

enum { K_EVENTFD, K_UNIX, K_TCP, K_UDP, K_TIMERFD, K_SIGNALFD, K_KINDS };

static const char *kind_name[] = { "eventfd", "unix", "tcp", "udp", "timerfd", "signalfd" };

static int tcp_pair(int *client) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t l = sizeof a;
    int ls = socket(AF_INET, SOCK_STREAM, 0);

    bind(ls, (struct sockaddr *)&a, sizeof a);
    listen(ls, 1);
    getsockname(ls, (struct sockaddr *)&a, &l);
    *client = socket(AF_INET, SOCK_STREAM, 0);
    if (connect(*client, (struct sockaddr *)&a, sizeof a) != 0) return -1;
    int c = accept(ls, NULL, NULL);
    close(ls);
    return c;
}

static void edge_kind(int kind) {
    int ep = epoll_create1(0), watch = -1, other = -1, sv[2], noise[2], spurious = 0, misses = 0;
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET }, out[4];
    uint64_t one = 1, big;
    char buf[64];
    sigset_t ss;
    pthread_t t;
    struct sockaddr_in ua = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };

    if (kind == K_EVENTFD) watch = eventfd(0, EFD_NONBLOCK);
    else if (kind == K_UNIX) { socketpair(AF_UNIX, SOCK_STREAM, 0, sv); watch = sv[0]; other = sv[1]; }
    else if (kind == K_TCP) watch = tcp_pair(&other);
    else if (kind == K_UDP) {
        socklen_t l = sizeof ua;
        watch = socket(AF_INET, SOCK_DGRAM, 0);
        other = socket(AF_INET, SOCK_DGRAM, 0);
        bind(watch, (struct sockaddr *)&ua, sizeof ua);
        getsockname(watch, (struct sockaddr *)&ua, &l);
    } else if (kind == K_TIMERFD) watch = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    else {
        sigemptyset(&ss);
        sigaddset(&ss, SIGUSR1);
        pthread_sigmask(SIG_BLOCK, &ss, NULL);
        watch = signalfd(-1, &ss, SFD_NONBLOCK);
    }
    CHECK(ep >= 0 && watch >= 0);
    ev.data.fd = watch;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, watch, &ev) == 0);
    CHECK(pipe(noise) == 0);
    noise_stop = 0;
    pthread_create(&t, NULL, noise_thread, noise);

    for (int round = 0; round < 3; round++) {
        struct itimerspec its = { .it_value = { 0, 2000000 } };
        struct signalfd_siginfo { uint32_t signo; uint8_t rest[124]; } si;

        if (kind == K_EVENTFD) (void)!write(watch, &one, 8);
        else if (kind == K_UNIX || kind == K_TCP) (void)!write(other, "ab", 2);
        else if (kind == K_UDP) sendto(other, "ab", 2, 0, (struct sockaddr *)&ua, sizeof ua);
        else if (kind == K_TIMERFD) timerfd_settime(watch, 0, &its, NULL);
        else raise(SIGUSR1);
        int n = epoll_wait(ep, out, 4, kind == K_TIMERFD ? 1000 : 0);
        if (n != 1) misses++;
        for (int i = 0; i < 300; i++)
            if (epoll_wait(ep, out, 4, 0) != 0) spurious++;     /* no new arrival: no new report */
        if (kind == K_EVENTFD) (void)!read(watch, &big, 8);
        else if (kind == K_TIMERFD) (void)!read(watch, &big, 8);
        else if (kind == K_SIGNALFD) (void)!read(watch, &si, sizeof si);
        else (void)!read(watch, buf, sizeof buf);
    }
    noise_stop = 1;
    pthread_join(t, NULL);
    if (misses || spurious) printf("  %s: %d missed, %d spurious\n", kind_name[kind], misses, spurious);
    CHECK(misses == 0 && spurious == 0);
    close(ep);
}

static void test_epoll_edge_all_kinds(void) {
    for (int k = 0; k < K_KINDS; k++) edge_kind(k);
}

/* AF_UNIX sockets and signalfds have a readiness counter each: traffic on another one is not an edge here. */
static void test_epoll_edge_per_object(void) {
    int ep = epoll_create1(0), a[2], b[2], spurious = 0, misses = 0;
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET }, out[4];
    char buf[8];

    CHECK(ep >= 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, a) == 0 && socketpair(AF_UNIX, SOCK_STREAM, 0, b) == 0);
    ev.data.fd = a[0];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, a[0], &ev) == 0);
    CHECK(write(a[1], "x", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    for (int i = 0; i < 200; i++) {
        CHECK(write(b[1], "n", 1) == 1);
        CHECK(read(b[0], buf, 1) == 1);
        if (epoll_wait(ep, out, 4, 0) != 0) spurious++;
    }
    CHECK(read(a[0], buf, 1) == 1 && write(a[1], "y", 1) == 1);
    if (epoll_wait(ep, out, 4, 0) != 1) misses++;
    CHECK(spurious == 0 && misses == 0);
    close(ep);

    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    sigaddset(&m, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &m, NULL);
    sigset_t m1, m2;
    sigemptyset(&m1); sigaddset(&m1, SIGUSR1);
    sigemptyset(&m2); sigaddset(&m2, SIGUSR2);
    int s1 = signalfd(-1, &m1, SFD_NONBLOCK), s2 = signalfd(-1, &m2, SFD_NONBLOCK);
    struct signalfd_siginfo si;
    ep = epoll_create1(0);
    ev.data.fd = s1;
    CHECK(s1 >= 0 && s2 >= 0 && ep >= 0 && epoll_ctl(ep, EPOLL_CTL_ADD, s1, &ev) == 0);
    raise(SIGUSR1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    spurious = 0;
    for (int i = 0; i < 50; i++) {
        raise(SIGUSR2);
        CHECK(read(s2, &si, sizeof si) == (ssize_t)sizeof si);
        if (epoll_wait(ep, out, 4, 0) != 0) spurious++;
    }
    CHECK(spurious == 0);
    CHECK(read(s1, &si, sizeof si) == (ssize_t)sizeof si);
    raise(SIGUSR1);
    CHECK(epoll_wait(ep, out, 4, 0) == 1);
    CHECK(read(s1, &si, sizeof si) == (ssize_t)sizeof si);
    close(ep); close(s1); close(s2);
    close(a[0]); close(a[1]); close(b[0]); close(b[1]);
}

/* /dev/fd, /dev/stdin and /proc/self/fd: reopen a descriptor by name, list the table, read the links. */
#include <dirent.h>
static void test_proc_fd(void) {
    int pp[2], fd, listed = 0, found = 0;
    char path[64], link[256], buf[16];

    CHECK(pipe(pp) == 0);
    snprintf(path, sizeof path, "/dev/fd/%d", pp[0]);
    fd = open(path, O_RDONLY);
    CHECK(fd >= 0 && fd != pp[0]);
    CHECK(write(pp[1], "hi", 2) == 2);
    CHECK(read(fd, buf, 16) == 2 && !memcmp(buf, "hi", 2));
    snprintf(path, sizeof path, "/proc/self/fd/%d", pp[1]);
    int w = open(path, O_WRONLY);
    CHECK(w >= 0 && write(w, "yo", 2) == 2 && read(pp[0], buf, 16) == 2 && !memcmp(buf, "yo", 2));
    ssize_t n = readlink(path, link, sizeof link - 1);
    CHECK(n > 6 && !strncmp(link, "pipe:[", 6));

    char name[64];
    snprintf(name, sizeof name, "/tmp/procfd.%d", (int)getpid());
    int f1 = open(name, O_CREAT | O_RDWR | O_TRUNC, 0600);
    CHECK(f1 >= 0 && write(f1, "abcdef", 6) == 6);
    snprintf(path, sizeof path, "/proc/self/fd/%d", f1);
    n = readlink(path, link, sizeof link - 1);
    CHECK(n == (ssize_t)strlen(name) && !strncmp(link, name, (size_t)n));
    int f2 = open(path, O_RDONLY);                          /* a file: a new description with its own offset */
    CHECK(f2 >= 0 && read(f2, buf, 3) == 3 && !memcmp(buf, "abc", 3));
    CHECK(lseek(f1, 0, SEEK_CUR) == 6);
    unlink(name);

    DIR *d = opendir("/proc/self/fd");
    CHECK(d != NULL);
    for (struct dirent *e; d && (e = readdir(d));) {
        int v = atoi(e->d_name);
        if (e->d_name[0] == '.') continue;
        listed++;
        if (v == f1 || v == f2 || v == pp[0]) found++;
    }
    if (d) closedir(d);
    CHECK(found == 3 && listed >= 6);
    int o = open("/dev/stdout", O_WRONLY);
    CHECK(o >= 0);
    close(o); close(f1); close(f2); close(fd); close(w); close(pp[0]); close(pp[1]);
}

/* Extended attributes on tmpfs: set, get, list, remove, flags, size probing. */
#include <sys/xattr.h>
static void test_xattr(void) {
    char name[64], buf[64], list[256];
    snprintf(name, sizeof name, "/tmp/xattr.%d", (int)getpid());
    int fd = open(name, O_CREAT | O_RDWR, 0600);

    CHECK(fd >= 0);
    CHECK(setxattr(name, "user.a", "one", 3, 0) == 0);
    CHECK(fsetxattr(fd, "user.b", "second", 6, XATTR_CREATE) == 0);
    CHECK(setxattr(name, "user.a", "x", 1, XATTR_CREATE) == -1 && errno == EEXIST);
    CHECK(setxattr(name, "user.c", "x", 1, XATTR_REPLACE) == -1 && errno == ENODATA);
    CHECK(setxattr(name, "user.a", "uno", 3, XATTR_REPLACE) == 0);
    CHECK(getxattr(name, "user.a", NULL, 0) == 3);
    CHECK(getxattr(name, "user.a", buf, 2) == -1 && errno == ERANGE);
    CHECK(fgetxattr(fd, "user.a", buf, sizeof buf) == 3 && !memcmp(buf, "uno", 3));
    CHECK(getxattr(name, "user.none", buf, sizeof buf) == -1 && errno == ENODATA);
    CHECK(listxattr(name, NULL, 0) == (ssize_t)(7 + 7));
    CHECK(listxattr(name, list, sizeof list) == 14 && !memcmp(list, "user.a\0user.b\0", 14));
    CHECK(setxattr(name, "bogus", "x", 1, 0) == -1 && errno == EOPNOTSUPP);
    CHECK(removexattr(name, "user.a") == 0 && removexattr(name, "user.a") == -1 && errno == ENODATA);
    CHECK(listxattr(name, list, sizeof list) == 7);
    CHECK(lsetxattr(name, "security.k", "v", 1, 0) == 0);
    close(fd);
    unlink(name);
    CHECK(getxattr("/", "user.a", buf, sizeof buf) == -1 && (errno == ENODATA || errno == EOPNOTSUPP));
}

/* A shared writable file mapping makes every read and write of any file consult the address spaces that hold one. With
 * several address spaces of a few hundred mappings each, reads must stay cheap (they were quadratic in the mappings, which
 * made everything crawl once a process had made a multiprocessing-style semaphore). */
static void test_shared_map_read_cost(void) {
    char name[64], other[64], buf[4096];
    snprintf(name, sizeof name, "/tmp/shm.%d", (int)getpid());
    snprintf(other, sizeof other, "/tmp/rd.%d", (int)getpid());
    int fd = open(name, O_CREAT | O_RDWR, 0600), rd = open(other, O_CREAT | O_RDWR, 0600);

    CHECK(fd >= 0 && rd >= 0 && ftruncate(fd, 4096) == 0);
    memset(buf, 7, sizeof buf);
    CHECK(pwrite(rd, buf, sizeof buf, 0) == (ssize_t)sizeof buf);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);                             /* what a read costs here (a debug kernel is several times slower) */
    for (int i = 0; i < 300; i++)
        if (pread(rd, buf, sizeof buf, 0) != (ssize_t)sizeof buf) { CHECK(0); break; }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    long base_us = (t1.tv_sec - t0.tv_sec) * 1000000 + (t1.tv_nsec - t0.tv_nsec) / 1000;
    char *shared = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    CHECK(shared != MAP_FAILED);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, rd, 0) != MAP_FAILED);      /* the file that is read is mapped too, like a library */
    for (int i = 0; i < 400; i++)                                    /* many neighbouring mappings with different protections */
        CHECK(mmap(NULL, 4096, (i & 1) ? PROT_READ : PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) != MAP_FAILED);
    pid_t kids[3];
    int gate[2];
    CHECK(pipe(gate) == 0);
    for (int k = 0; k < 3; k++) {
        kids[k] = fork();
        if (kids[k] == 0) {
            char c;
            close(gate[1]);
            (void)read(gate[0], &c, 1);                              /* holds its copy of the mappings until released */
            _exit(0);
        }
    }
    struct timespec a, b;
    clock_gettime(CLOCK_MONOTONIC, &a);
    for (int i = 0; i < 3000; i++)
        if (pread(rd, buf, sizeof buf, 0) != (ssize_t)sizeof buf) { CHECK(0); break; }
    clock_gettime(CLOCK_MONOTONIC, &b);
    long ms = (b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000;
    long limit_ms = base_us * 10 * 4 / 1000 + 1000;                  /* 3000 reads at 4 times the plain cost (10 x 300 reads) */
    CHECK(ms < limit_ms);
    if (ms >= limit_ms) printf("  3000 reads took %ld ms, 300 plain ones %ld us\n", ms, base_us);
    close(gate[1]);
    for (int k = 0; k < 3; k++) waitpid(kids[k], NULL, 0);
    munmap(shared, 4096);
    close(fd);
    close(rd);
    unlink(name);
    unlink(other);
}

/* Address spaces with a dirty shared file mapping write it back when their last user exits, which takes a while; readers of
 * other files meanwhile walk the list of such address spaces. They must never take a reference on one that is already going
 * away (that freed it twice). */
static volatile int g_reading;
static void *reader_main(void *arg) {
    char buf[4096];
    int rd = *(int *)arg;

    while (g_reading)
        if (pread(rd, buf, sizeof buf, 0) < 0) break;
    return NULL;
}

static void test_shared_map_exit_race(void) {
    char name[64], other[64], buf[4096];
    snprintf(name, sizeof name, "/tmp/shx.%d", (int)getpid());
    snprintf(other, sizeof other, "/tmp/rdx.%d", (int)getpid());
    int fd = open(name, O_CREAT | O_RDWR, 0600), rd = open(other, O_CREAT | O_RDWR, 0600);

    CHECK(fd >= 0 && rd >= 0 && ftruncate(fd, 4096) == 0);
    memset(buf, 1, sizeof buf);
    CHECK(pwrite(rd, buf, sizeof buf, 0) == (ssize_t)sizeof buf);
    CHECK(mmap(NULL, 4096, PROT_READ, MAP_PRIVATE, rd, 0) != MAP_FAILED);
    pthread_t th[2];
    g_reading = 1;
    for (int i = 0; i < 2; i++) CHECK(pthread_create(&th[i], NULL, reader_main, &rd) == 0);
    int bad = 0;
    for (int i = 0; i < 150; i++) {
        pid_t p = fork();
        if (p == 0) {
            char *m = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
            if (m != MAP_FAILED) m[i & 255] = (char)i;               /* dirty: the exit writes it back */
            _exit(0);
        }
        int st = 0;
        if (p < 0 || waitpid(p, &st, 0) != p || !WIFEXITED(st) || WEXITSTATUS(st)) bad++;
    }
    g_reading = 0;
    for (int i = 0; i < 2; i++) pthread_join(th[i], NULL);
    CHECK(bad == 0);
    close(fd);
    close(rd);
    unlink(name);
    unlink(other);
}

static void test_epoll_block(void) {
    int ep = epoll_create1(0), ev_fd = eventfd(0, 0), tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK);
    struct epoll_event ev = { .events = EPOLLIN }, out[4];
    pthread_t t;
    ev.data.fd = ev_fd;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, ev_fd, &ev) == 0);
    pthread_create(&t, 0, delayed_event, (void *)(long)ev_fd);
    CHECK(epoll_wait(ep, out, 4, 2000) == 1 && out[0].data.fd == ev_fd);   /* a blocked waiter is woken from another thread */
    pthread_join(t, 0);
    uint64_t drain;
    CHECK(read(ev_fd, &drain, 8) == 8);

    ev.data.fd = tfd;                                   /* timerfd: one-shot then periodic */
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, tfd, &ev) == 0);
    struct itimerspec its = { { 0, 0 }, { 0, 30000000 } }, cur;
    CHECK(timerfd_settime(tfd, 0, &its, 0) == 0);
    uint64_t n = 0;
    CHECK(read(tfd, &n, 8) < 0 && errno == EAGAIN);
    CHECK(epoll_wait(ep, out, 4, 2000) >= 1);
    CHECK(read(tfd, &n, 8) == 8 && n == 1);
    its.it_value.tv_nsec = 10000000; its.it_interval.tv_nsec = 10000000;
    CHECK(timerfd_settime(tfd, 0, &its, 0) == 0);
    usleep(55000);
    CHECK(read(tfd, &n, 8) == 8 && n >= 3 && n <= 6);
    CHECK(timerfd_gettime(tfd, &cur) == 0 && cur.it_interval.tv_nsec == 10000000 && cur.it_value.tv_nsec > 0);
    memset(&its, 0, sizeof(its));
    CHECK(timerfd_settime(tfd, 0, &its, 0) == 0);
    CHECK(timerfd_gettime(tfd, &cur) == 0 && cur.it_value.tv_sec == 0 && cur.it_value.tv_nsec == 0);
    CHECK(timerfd_create(99, 0) < 0 && errno == EINVAL);
    close(tfd); close(ev_fd); close(ep);
}

static void test_signalfd(void) {
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    sigaddset(&m, SIGUSR2);
    sigprocmask(SIG_BLOCK, &m, 0);
    int fd = signalfd(-1, &m, SFD_NONBLOCK);
    struct signalfd_siginfo si;
    CHECK(fd >= 0);
    CHECK(read(fd, &si, sizeof(si)) < 0 && errno == EAGAIN);
    kill(getpid(), SIGUSR1);
    struct pollfd p = { fd, POLLIN, 0 };
    CHECK(poll(&p, 1, 0) == 1);
    CHECK(read(fd, &si, sizeof(si)) == sizeof(si) && si.ssi_signo == SIGUSR1);
    CHECK(read(fd, &si, sizeof(si)) < 0 && errno == EAGAIN);
    int ep = epoll_create1(0);                          /* woken while blocked in epoll_wait */
    struct epoll_event ev = { .events = EPOLLIN, .data.fd = fd }, out[2];
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
    CHECK(epoll_wait(ep, out, 2, 0) == 0);
    syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR2);
    CHECK(epoll_wait(ep, out, 2, 1000) == 1);
    CHECK(read(fd, &si, sizeof(si)) == sizeof(si) && si.ssi_signo == SIGUSR2);
    close(ep); close(fd);
    sigprocmask(SIG_UNBLOCK, &m, 0);
}

static void test_ppoll_select(void) {
    int pp[2];
    struct pollfd p;
    struct timespec ts = { 0, 20000000 };
    pipe(pp);
    p = (struct pollfd){ pp[0], POLLIN, 0 };
    CHECK(ppoll(&p, 1, &ts, 0) == 0);
    write(pp[1], "a", 1);
    CHECK(ppoll(&p, 1, &ts, 0) == 1 && p.revents == POLLIN);
    p.fd = -1;
    CHECK(ppoll(&p, 1, &ts, 0) == 0);
    fd_set rs;
    FD_ZERO(&rs); FD_SET(pp[0], &rs);
    CHECK(pselect(pp[0] + 1, &rs, 0, 0, &ts, 0) == 1 && FD_ISSET(pp[0], &rs));
    char c; read(pp[0], &c, 1);
    FD_ZERO(&rs); FD_SET(pp[0], &rs);
    CHECK(pselect(pp[0] + 1, &rs, 0, 0, &ts, 0) == 0);
    close(pp[0]); close(pp[1]);
}

static uint32_t fx;

static void *futex_waiter(void *arg) {
    (void)arg;
    long r = syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0);
    return (void *)(r == 0 ? 0 : (long)errno + 1);
}

static void test_futex(void) {
    struct timespec rel = { 0, 20000000 };
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 1, 0, 0, 0) < 0 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAIT_PRIVATE, 0, &rel, 0, 0) < 0 && errno == ETIMEDOUT);
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    now.tv_nsec += 20000000;
    if (now.tv_nsec >= 1000000000) { now.tv_sec++; now.tv_nsec -= 1000000000; }
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAIT_BITSET_PRIVATE, 0, &now, 0, FUTEX_BITSET_MATCH_ANY) < 0 && errno == ETIMEDOUT);
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0) == 0);
    pthread_t t[3];
    for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, futex_waiter, 0);
    usleep(30000);
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAKE_PRIVATE, 1, 0, 0, 0) == 1);
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAKE_PRIVATE, 5, 0, 0, 0) == 2);
    for (int i = 0; i < 3; i++) pthread_join(t[i], 0);

    static uint32_t other;                               /* requeue and wake-op */
    for (int i = 0; i < 3; i++) pthread_create(&t[i], 0, futex_waiter, 0);
    usleep(30000);
    CHECK(syscall(SYS_futex, &fx, FUTEX_CMP_REQUEUE_PRIVATE, 1, 2, &other, 1) < 0 && errno == EAGAIN);
    CHECK(syscall(SYS_futex, &fx, FUTEX_CMP_REQUEUE_PRIVATE, 1, 2, &other, 0) == 3);
    CHECK(syscall(SYS_futex, &other, FUTEX_WAKE_PRIVATE, 10, 0, 0, 0) == 2);
    for (int i = 0; i < 3; i++) pthread_join(t[i], 0);
    CHECK(syscall(SYS_futex, &fx, FUTEX_WAKE_OP_PRIVATE, 1, 1, &other, FUTEX_OP(FUTEX_OP_ADD, 5, FUTEX_OP_CMP_EQ, 0)) == 0 && other == 5);
    CHECK(syscall(SYS_futex, &fx, 0x7f, 0, 0, 0, 0) < 0 && errno == ENOSYS);
    CHECK(syscall(SYS_futex, 0, FUTEX_WAIT_PRIVATE, 0, 0, 0, 0) < 0 && errno == EFAULT);
}

static void on_alarm(int sig) { (void)sig; }

static void test_small(void) {
    char name[16];
    CHECK(prctl(PR_SET_NAME, "thr-test-name-too-long") == 0 && prctl(PR_GET_NAME, name) == 0 && strcmp(name, "thr-test-name-t") == 0);
    int sig = -1;
    CHECK(prctl(PR_SET_PDEATHSIG, SIGTERM) == 0 && prctl(PR_GET_PDEATHSIG, &sig) == 0 && sig == SIGTERM);
    CHECK(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0 && prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    CHECK(prctl(0x7777) < 0 && errno == EINVAL);

    struct timespec ts;
    int ids[] = { CLOCK_REALTIME, CLOCK_MONOTONIC, CLOCK_MONOTONIC_RAW, CLOCK_BOOTTIME, CLOCK_REALTIME_COARSE, CLOCK_MONOTONIC_COARSE,
                  CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID };
    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) CHECK(clock_gettime(ids[i], &ts) == 0 && clock_getres(ids[i], &ts) == 0);
    CHECK(clock_gettime(77, &ts) < 0 && errno == EINVAL);

    volatile unsigned long x = 0;
    for (unsigned long i = 0; i < 3000000; i++) x += i;
    struct rusage ru;
    CHECK(getrusage(RUSAGE_SELF, &ru) == 0 && getrusage(RUSAGE_THREAD, &ru) == 0 && getrusage(RUSAGE_CHILDREN, &ru) == 0);
    CHECK(getrusage(55, &ru) < 0 && errno == EINVAL);
    CHECK(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) == 0 && (ts.tv_sec || ts.tv_nsec));

    struct sigaction sa = { .sa_handler = on_alarm };
    sigaction(SIGALRM, &sa, 0);
    CHECK(alarm(100) == 0 && alarm(0) >= 99);
    struct itimerval it = { { 0, 0 }, { 0, 30000 } }, old;
    CHECK(setitimer(ITIMER_REAL, &it, 0) == 0);
    CHECK(getitimer(ITIMER_REAL, &old) == 0 && old.it_value.tv_usec > 0);
    CHECK(pause() < 0 && errno == EINTR);
    it.it_value.tv_usec = 0;
    CHECK(setitimer(ITIMER_REAL, &it, &old) == 0);

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(0, &set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) == 0);
    CPU_ZERO(&set);
    CHECK(sched_setaffinity(0, sizeof(set), &set) < 0 && errno == EINVAL);
    CHECK(sched_getaffinity(1 << 20, sizeof(set), &set) < 0 && errno == ESRCH);
    CHECK(syscall(SYS_sched_getscheduler, 0) == SCHED_OTHER && syscall(SYS_sched_get_priority_max, SCHED_FIFO) == 99 &&
          syscall(SYS_sched_get_priority_min, SCHED_OTHER) == 0);        /* musl stubs the libc wrappers */
    struct sched_param sp;
    sp.sched_priority = 5;
    CHECK(syscall(SYS_sched_getparam, 0, &sp) == 0 && sp.sched_priority == 0);
}

static void on_usr1(int sig) { (void)sig; }

static void test_sigwait(void) {
    sigset_t m;
    sigemptyset(&m);
    sigaddset(&m, SIGUSR1);
    sigprocmask(SIG_BLOCK, &m, 0);
    struct timespec ts = { 0, 10000000 };
    CHECK(sigtimedwait(&m, 0, &ts) < 0 && errno == EAGAIN);
    kill(getpid(), SIGUSR1);
    siginfo_t si;
    CHECK(sigtimedwait(&m, &si, &ts) == SIGUSR1 && si.si_signo == SIGUSR1);
    signal(SIGUSR1, on_usr1);
    sigset_t none;
    sigemptyset(&none);
    kill(getpid(), SIGUSR1);
    CHECK(sigsuspend(&none) < 0 && errno == EINTR);
    sigprocmask(SIG_UNBLOCK, &m, 0);
}

static void test_mm(void) {
    size_t pg = 4096;
    char *a = mmap(0, 2 * pg, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(a != MAP_FAILED);
    memset(a, 0x5a, 2 * pg);
    CHECK(madvise(a, 2 * pg, MADV_DONTNEED) == 0 && a[0] == 0 && a[pg + 5] == 0);       /* zero again after DONTNEED */
    a[3] = 9;
    CHECK(madvise(a, pg, MADV_WILLNEED) == 0 && madvise(a, pg, MADV_NORMAL) == 0 && a[3] == 9);
    CHECK(madvise(a + 1, pg, MADV_NORMAL) < 0 && errno == EINVAL);
    CHECK(madvise(a, pg, 9999) < 0 && errno == EINVAL);
    CHECK(mlock(a, pg) == 0 && munlock(a, pg) == 0 && mlockall(MCL_CURRENT) == 0 && munlockall() == 0);
    CHECK(msync(a, pg, MS_SYNC) == 0 && msync(a + 1, pg, MS_SYNC) < 0);

    char *b = mremap(a, 2 * pg, 8 * pg, MREMAP_MAYMOVE);                                // grow (maybe move): contents stay
    CHECK(b != MAP_FAILED && b[3] == 9);
    b[7 * pg] = 4;
    CHECK(b[7 * pg] == 4);
    char *c = mremap(b, 8 * pg, pg, 0);                                                 // shrink in place
    CHECK(c == b && c[3] == 9);
    CHECK(mremap(c, pg, 4 * pg, 0) != MAP_FAILED || errno == ENOMEM);
    CHECK(mremap(c, 0, pg, 0) == MAP_FAILED && errno == EINVAL);
    munmap(c, pg);
}

int main(void) {
    RUN(test_eventfd);
    RUN(test_epoll);
    RUN(test_epoll_edge_unrelated_wakes);
    RUN(test_epoll_edge_all_kinds);
    RUN(test_epoll_edge_per_object);
    RUN(test_proc_fd);
    RUN(test_xattr);
    RUN(test_shared_map_read_cost);
    RUN(test_shared_map_exit_race);
    RUN(test_epoll_block);
    RUN(test_signalfd);
    RUN(test_ppoll_select);
    RUN(test_futex);
    RUN(test_small);
    RUN(test_sigwait);
    RUN(test_mm);
    REPORT("thr_events");
}
