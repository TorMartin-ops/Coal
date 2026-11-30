/* File mappings: MAP_PRIVATE keeps writes to itself, MAP_SHARED writes reach the file (msync, munmap, exit), shared
 * mappings are shared with fork children, mincore, mprotect on a mapping, rights checks. */
#define _GNU_SOURCE
#include <errno.h>
#include <setjmp.h>
#include <signal.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include "check.h"

#define PAGE 4096
#define PAGES 4

static char path[64];

static int make_file(void) {
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    char pg[PAGE];

    for (int i = 0; i < PAGES; i++) {
        memset(pg, 'A' + i, sizeof pg);
        if (write(fd, pg, sizeof pg) != sizeof pg) return -1;
    }
    return fd;
}

static int file_byte(long off) {
    unsigned char c = 0;
    int fd = open(path, O_RDONLY);
    long n = pread(fd, &c, 1, off);

    close(fd);
    return n == 1 ? c : -1;
}

static void private_map(void) {
    int fd = make_file();
    char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);

    CHECK(p != MAP_FAILED);
    CHECK(p[0] == 'A' && p[PAGE] == 'B' && p[3 * PAGE + 100] == 'D');
    p[0] = 'x';
    msync(p, PAGE, MS_SYNC);
    munmap(p, PAGES * PAGE);
    CHECK(file_byte(0) == 'A');                             /* never reached the file */
    char *q = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, 2 * PAGE);   /* an offset */
    CHECK(q != MAP_FAILED && q[0] == 'C');
    munmap(q, PAGE);
    CHECK(mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fd, 100) == MAP_FAILED && errno == EINVAL);   /* unaligned offset */
    close(fd);
}

static void shared_map(void) {
    int fd = make_file();
    char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    CHECK(p != MAP_FAILED);
    CHECK(p[PAGE] == 'B');
    p[PAGE] = 'y';
    p[3 * PAGE + 5] = 'z';
    CHECK(msync(p, PAGES * PAGE, MS_SYNC) == 0);
    CHECK(file_byte(PAGE) == 'y' && file_byte(3 * PAGE + 5) == 'z' && file_byte(0) == 'A');
    p[2 * PAGE] = 'w';
    munmap(p, PAGES * PAGE);                                /* munmap keeps the write as well */
    CHECK(file_byte(2 * PAGE) == 'w');
    close(fd);

    int ro = open(path, O_RDONLY);                          /* a shared writable mapping needs a descriptor that can write */
    CHECK(mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, ro, 0) == MAP_FAILED && errno == EACCES);
    char *r = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(r != MAP_FAILED && r[0] == 'A');
    CHECK(mprotect(r, PAGE, PROT_READ) == 0);
    munmap(r, PAGE);
    close(ro);
}

static void shared_fork(void) {
    int fd = make_file();
    volatile char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    CHECK(p != MAP_FAILED);
    pid_t c = fork();
    if (c == 0) {
        p[10] = 'c';                                        /* the parent must see this at once */
        p[PAGE + 10] = 'd';
        _exit(0);                                           /* and the file gets it when the child's mapping goes away */
    }
    int st;
    waitpid(c, &st, 0);
    CHECK(WIFEXITED(st) && p[10] == 'c' && p[PAGE + 10] == 'd');
    CHECK(file_byte(10) == 'c' && file_byte(PAGE + 10) == 'd');
    munmap((void *)p, PAGES * PAGE);
    close(fd);
}

static void coherent_with_io(void) {            /* read and write on the file see the mapping, and the mapping sees them */
    int fd = make_file();
    char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char b = 0;

    CHECK(p != MAP_FAILED);
    p[7] = 'M';
    CHECK(pread(fd, &b, 1, 7) == 1 && b == 'M');            /* no msync in between */
    b = 'W';
    CHECK(pwrite(fd, &b, 1, PAGE + 3) == 1);
    CHECK(p[PAGE + 3] == 'W');                              /* a write to the file shows in the mapping */
    CHECK(lseek(fd, 100, SEEK_SET) == 100 && read(fd, &b, 1) == 1 && b == 'A');
    munmap(p, PAGES * PAGE);
    close(fd);
}

static void exit_writes_back(void) {
    pid_t c = fork();
    if (c == 0) {
        int fd = open(path, O_RDWR);
        char *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        p[20] = 'e';
        _exit(0);                                           /* no msync, no munmap */
    }
    int st;
    waitpid(c, &st, 0);
    CHECK(file_byte(20) == 'e');
}

static void truncated(void) {
    int fd = make_file();
    char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    p[3 * PAGE] = 'q';
    CHECK(ftruncate(fd, PAGE + 100) == 0);
    CHECK(msync(p, PAGES * PAGE, MS_SYNC) == 0);
    struct stat st;
    fstat(fd, &st);
    CHECK(st.st_size == PAGE + 100);                        /* writing back never grows the file */
    munmap(p, PAGES * PAGE);
    close(fd);
}

static void two_views_one_page(void) {                      /* one frame behind every shared mapping of the file */
    int fd = make_file(), fd2 = open(path, O_RDWR);
    char *a = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *b = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd2, 0);

    CHECK(a != MAP_FAILED && b != MAP_FAILED && a != b);
    CHECK(b[5] == 'A');
    a[5] = 'S';
    CHECK(b[5] == 'S');                                     /* at once, no msync, no system call */
    b[6] = 'T';
    CHECK(a[6] == 'T');
    pid_t c = fork();
    if (c == 0) {
        a[8] = 'K';
        _exit(b[8] == 'K' ? 0 : 1);
    }
    int st = 0;
    CHECK(waitpid(c, &st, 0) == c && WIFEXITED(st) && WEXITSTATUS(st) == 0);
    CHECK(a[8] == 'K' && b[8] == 'K');                      /* the child's write is the parent's */
    munmap(a, PAGE);
    munmap(b, PAGE);
    CHECK(file_byte(5) == 'S' && file_byte(6) == 'T' && file_byte(8) == 'K');
    close(fd);
    close(fd2);
}

static void private_copy_on_write(void) {                   /* a private page is shared with the file until it is written */
    int fd = make_file();
    char *sh = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *pr = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    char b = 'Z';

    CHECK(sh != MAP_FAILED && pr != MAP_FAILED);
    CHECK(pr[10] == 'A');                                   /* read-only mapped from the cache */
    sh[10] = 'N';
    CHECK(pr[10] == 'N');                                   /* untouched private pages follow the file */
    pr[10] = 'P';                                           /* the copy */
    CHECK(sh[10] == 'N' && pr[10] == 'P');
    sh[10] = 'O';
    CHECK(pr[10] == 'P');
    CHECK(pwrite(fd, &b, 1, 11) == 1 && pr[11] == 'A');                   /* the copy is a snapshot */
    munmap(sh, PAGE);
    munmap(pr, PAGE);
    CHECK(file_byte(10) == 'O');
    close(fd);
}

static sigjmp_buf g_jmp;
static void on_bus(int sig) { (void)sig; siglongjmp(g_jmp, 1); }

static void beyond_the_end(void) {                          /* a page wholly past the end of the file is SIGBUS */
    int fd = make_file();
    CHECK(ftruncate(fd, PAGE + 10) == 0);
    char *p = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    struct sigaction sa = { .sa_handler = on_bus }, old;

    CHECK(p != MAP_FAILED);
    sigaction(SIGBUS, &sa, &old);
    CHECK(p[PAGE + 9] == 'B');                              /* the last page of the file */
    CHECK(p[PAGE + 20] == 0);                               /* the rest of that page reads as zero */
    volatile int got = 0;
    if (sigsetjmp(g_jmp, 1) == 0) got = p[2 * PAGE];
    else got = -1;
    CHECK(got == -1);
    got = 0;
    if (sigsetjmp(g_jmp, 1) == 0) p[2 * PAGE + 5] = 1;
    else got = -1;
    CHECK(got == -1);
    sigaction(SIGBUS, &old, NULL);
    munmap(p, 3 * PAGE);
    close(fd);
}

static void dirty_pages_reach_the_file(void) {              /* sync() and the flusher write mapped pages back while mapped */
    int fd = make_file();
    char *p = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);

    p[2 * PAGE + 1] = 'd';
    sync();
    CHECK(file_byte(2 * PAGE + 1) == 'd');
    p[2 * PAGE + 2] = 'e';
    CHECK(msync(p, PAGES * PAGE, MS_ASYNC) == 0);
    munmap(p, PAGES * PAGE);
    CHECK(file_byte(2 * PAGE + 2) == 'e');
    close(fd);
}

static void truncate_zaps_mappings(void) {                  /* shrinking a file takes its pages out of every mapping */
    int fd = make_file();
    char *sh = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    char *pr = mmap(NULL, PAGES * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0);
    struct sigaction sa = { .sa_handler = on_bus }, old;
    volatile int got;

    CHECK(sh != MAP_FAILED && pr != MAP_FAILED);
    for (int i = 0; i < PAGES; i++) CHECK(sh[i * PAGE] == 'A' + i && pr[i * PAGE] == 'A' + i);
    pr[3 * PAGE + 1] = 'p';                                 /* a private copy of the last page */
    sigaction(SIGBUS, &sa, &old);
    int fd2 = open(path, O_RDWR | O_TRUNC);                 /* another opener empties it */
    CHECK(fd2 >= 0);
    got = 0;
    if (sigsetjmp(g_jmp, 1) == 0) got = sh[0]; else got = -1;
    CHECK(got == -1);
    got = 0;
    if (sigsetjmp(g_jmp, 1) == 0) got = pr[PAGE]; else got = -1;
    CHECK(got == -1);
    CHECK(pr[3 * PAGE + 1] == 'p');                         /* private copies are not the file's */
    CHECK(ftruncate(fd, 2 * PAGE + 5) == 0);                /* growing again: zeros, not the old bytes */
    CHECK(sh[PAGE + 100] == 0 && sh[2 * PAGE + 4] == 0);
    sh[2 * PAGE + 4] = 'g';
    CHECK(ftruncate(fd, PAGE) == 0);
    got = 0;
    if (sigsetjmp(g_jmp, 1) == 0) got = sh[2 * PAGE + 4]; else got = -1;
    CHECK(got == -1);
    sigaction(SIGBUS, &old, NULL);
    munmap(sh, PAGES * PAGE);
    munmap(pr, PAGES * PAGE);
    close(fd);
    close(fd2);
}

static void unlinked_and_replaced(void) {                   /* files that lose their last name are freed once nothing maps them */
    char other[80];
    snprintf(other, sizeof other, "%s.new", path);
    int fd = make_file();
    char *p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    int nf = open(other, O_RDWR | O_CREAT | O_TRUNC, 0644);

    CHECK(p != MAP_FAILED && nf >= 0 && write(nf, "x", 1) == 1);
    p[0] = 'u';
    CHECK(rename(other, path) == 0);                        /* replaces the mapped file */
    CHECK(p[0] == 'u');                                     /* still mapped */
    munmap(p, PAGE);
    close(fd);
    close(nf);
    int again = open(path, O_RDWR);                         /* the new file */
    CHECK(again >= 0 && lseek(again, 0, SEEK_END) == 1);
    close(again);
    for (int i = 0; i < 3; i++) {                           /* map, touch, rename over, repeatedly: nothing may stay allocated */
        int a = open(other, O_RDWR | O_CREAT | O_TRUNC, 0644);
        CHECK(write(a, "abc", 3) == 3);
        char *m = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, a, 0);
        CHECK(m != MAP_FAILED && m[1] == 'b');
        munmap(m, PAGE);
        close(a);
        CHECK(rename(other, path) == 0);
    }
}

static void residency(void) {
    int fd = make_file();
    char *p = mmap(NULL, 3 * PAGE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned char vec[3];

    CHECK(p != MAP_FAILED);
    p[PAGE] = 1;
    CHECK(mincore(p, 3 * PAGE, vec) == 0);
    CHECK(vec[1] & 1);                                      /* touched */
    CHECK(mincore(p + 1, PAGE, vec) == -1 && errno == EINVAL);
    munmap(p, 3 * PAGE);
    CHECK(mincore(p, PAGE, vec) == -1 && errno == ENOMEM);         /* no longer mapped */
    close(fd);
}

int main(int argc, char **argv) {
    snprintf(path, sizeof path, "%s/mmap_file_%d", argc > 1 ? argv[1] : "/tmp", (int)getpid());   /* the directory picks the file system */
    RUN(private_map);
    RUN(shared_map);
    RUN(shared_fork);
    RUN(coherent_with_io);
    RUN(exit_writes_back);
    RUN(truncated);
    RUN(two_views_one_page);
    RUN(private_copy_on_write);
    RUN(beyond_the_end);
    RUN(dirty_pages_reach_the_file);
    RUN(truncate_zaps_mappings);
    RUN(unlinked_and_replaced);
    RUN(residency);
    unlink(path);
    REPORT("mmap_file");
}
