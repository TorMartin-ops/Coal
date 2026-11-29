/* File mappings: MAP_PRIVATE keeps writes to itself, MAP_SHARED writes reach the file (msync, munmap, exit), shared
 * mappings are shared with fork children, mincore, mprotect on a mapping, rights checks. */
#define _GNU_SOURCE
#include <errno.h>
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

int main(void) {
    snprintf(path, sizeof path, "/tmp/mmap_file_%d", (int)getpid());
    RUN(private_map);
    RUN(shared_map);
    RUN(shared_fork);
    RUN(coherent_with_io);
    RUN(exit_writes_back);
    RUN(truncated);
    RUN(residency);
    unlink(path);
    REPORT("mmap_file");
}
