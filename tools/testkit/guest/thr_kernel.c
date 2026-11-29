/* Thread-group semantics through raw clone and friends: ids, CLEARTID, tkill, exit, exec, wait, /proc/<pid>/task. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "check.h"

#define THREAD_FLAGS (CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD | CLONE_SYSVSEM)
#define STACK (64 * 1024)
#define FUTEX_WAIT 0
#define FUTEX_WAKE 1

static char *new_stack(void) { return (char *)mmap(0, STACK, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) + STACK; }
static long gettid_(void) { return syscall(SYS_gettid); }

static volatile long child_tgid, child_tid, shared_word;
static volatile int ctid;

static int child_fn(void *arg) {
    child_tgid = getpid();
    child_tid = gettid_();
    shared_word = (long)arg;
    return 0;                                           /* exit of the thread only */
}

static void wait_zero(volatile int *w) {
    int v;
    while ((v = *w) != 0) syscall(SYS_futex, w, FUTEX_WAIT, v, 0, 0, 0);
}

static void test_clone(void) {
    int ptid = 0;
    ctid = 1;
    long tid = clone(child_fn, new_stack(), THREAD_FLAGS | CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID, (void *)42, &ptid, 0, (void *)&ctid);
    CHECK(tid > 0 && tid == ptid);
    wait_zero(&ctid);                                   /* the kernel clears it and wakes us when the thread has gone */
    CHECK(child_tgid == getpid() && child_tid == tid && child_tid != getpid() && shared_word == 42);

    CHECK(clone(child_fn, new_stack(), CLONE_THREAD | CLONE_VM, 0) < 0 && errno == EINVAL);              /* THREAD needs SIGHAND */
    CHECK(clone(child_fn, new_stack(), CLONE_SIGHAND, 0) < 0 && errno == EINVAL);                           /* SIGHAND needs VM */

    struct { uint64_t flags, pidfd, child_tid, parent_tid, exit_signal, stack, stack_size, tls; } args;
    memset(&args, 0, sizeof(args));
    char *stk = new_stack() - STACK;
    ctid = 1;
    args.flags = THREAD_FLAGS | CLONE_CHILD_CLEARTID | CLONE_PARENT_SETTID;
    args.child_tid = (uintptr_t)&ctid;
    args.parent_tid = (uintptr_t)&ptid;
    args.stack = (uintptr_t)stk;
    args.stack_size = STACK;
    /* clone3 returns in both threads: the new one leaves through exit at once, touching nothing on its stack */
    long r;
    __asm__ volatile("syscall\n\ttest %%rax, %%rax\n\tjnz 1f\n\tmov $60, %%eax\n\txor %%edi, %%edi\n\tsyscall\n1:"
                     : "=a"(r) : "0"(435L), "D"(&args), "S"(64L) : "rcx", "r11", "memory");
    CHECK(r > 0 && r == ptid);
    wait_zero(&ctid);
    CHECK(syscall(SYS_clone3, &args, 8) < 0 && errno == EINVAL);
}

static int tid_of_thread;

static void *sleeper(void *arg) { (void)arg; tid_of_thread = (int)gettid_(); sleep(5); return 0; }

static void test_tkill(void) {
    pthread_t t;
    pthread_create(&t, 0, sleeper, 0);
    while (!tid_of_thread) usleep(1000);
    CHECK(syscall(SYS_tgkill, getpid(), tid_of_thread, 0) == 0);
    CHECK(syscall(SYS_tgkill, getpid() + 1, tid_of_thread, 0) < 0 && errno == ESRCH);
    CHECK(syscall(SYS_tkill, 0x3fffff, 0) < 0 && errno == ESRCH);
    CHECK(syscall(SYS_tkill, -1, 0) < 0 && errno == EINVAL);
    int n = 0;                                          /* /proc/self/task lists both */
    DIR *d = opendir("/proc/self/task");
    CHECK(d != 0);
    for (struct dirent *e; d && (e = readdir(d));) n += e->d_name[0] >= '0' && e->d_name[0] <= '9';
    if (d) closedir(d);
    CHECK(n == 2);
    pthread_cancel(t);
    pthread_join(t, 0);
}

static int status_of(pid_t pid) {
    int st = -1;
    return waitpid(pid, &st, 0) == pid ? st : -1;
}

static void *exit_after(void *arg) { usleep((long)arg); exit(3); }
static void *group_killer(void *arg) { (void)arg; usleep(10000); syscall(SYS_tgkill, getpid(), getpid(), SIGKILL); return 0; }
static void *exec_thread(void *arg) { execl((char *)arg, (char *)arg, "execd", (char *)0); _exit(99); }

static void test_groups(const char *self) {
    struct timespec a, b;
    pid_t pid = fork();                                 /* the leader leaves first; the group lives until the last thread exits */
    if (pid == 0) {
        pthread_t t;
        pthread_create(&t, 0, exit_after, (void *)60000);
        pthread_exit(0);
    }
    clock_gettime(CLOCK_MONOTONIC, &a);
    int st = status_of(pid);
    clock_gettime(CLOCK_MONOTONIC, &b);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 3);
    CHECK((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 >= 50);

    pid = fork();                                       /* a fatal signal to one thread takes the group down */
    if (pid == 0) {
        pthread_t t;
        pthread_create(&t, 0, group_killer, 0);
        for (;;) pause();
    }
    st = status_of(pid);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGKILL);

    pid = fork();                                       /* execve in a thread: the other threads vanish, the pid stays */
    if (pid == 0) {
        pthread_t t, s;
        pthread_create(&s, 0, sleeper, 0);
        pthread_create(&t, 0, exec_thread, (void *)self);
        for (;;) pause();
    }
    st = status_of(pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 0);

    pid = fork();                                       /* thread exit without exit_group leaves the process running */
    if (pid == 0) {
        ctid = 1;
        clone(child_fn, new_stack(), THREAD_FLAGS | CLONE_CHILD_CLEARTID, 0, 0, 0, (void *)&ctid);
        wait_zero(&ctid);
        _exit(4);
    }
    st = status_of(pid);
    CHECK(WIFEXITED(st) && WEXITSTATUS(st) == 4);

    pid = fork();                                       /* vfork shares memory until exec or exit */
    if (pid == 0) _exit(0);
    status_of(pid);
}

static void test_misc(void) {
    CHECK(syscall(SYS_set_tid_address, &ctid) == gettid_());
    CHECK(syscall(334 /* rseq */, 0, 0, 0, 0) < 0);           /* ENOSYS here; a glibc host has registered one already */
    CHECK(syscall(SYS_set_robust_list, 0, 7) < 0 && errno == EINVAL);
    void *head = 0;
    size_t len = 0;
    CHECK(syscall(SYS_get_robust_list, 0, &head, &len) == 0);
    long v = 0;
    pid_t pid = vfork();
    if (pid == 0) { shared_word = 77; _exit(0); }
    (void)v;
    CHECK(shared_word == 77);                           /* the child ran in our memory and finished before vfork returned */
    status_of(pid);
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "execd")) { printf("execd pid %d\n", getpid() > 0); return 0; }
    RUN(test_clone);
    RUN(test_tkill);
    RUN_ARG(test_groups, argv[0]);
    RUN(test_misc);
    REPORT("thr_kernel");
}
