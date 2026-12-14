/* Regression checks for the findings of the security audit (reports/security_audit.md). The same source runs on a Linux
 * host; every expectation here is Linux behaviour. */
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

static char dir[64] = "/tmp";

static int make_file(const char *name, size_t size, char fill, char *path, size_t cap) {
    char pg[PAGE];
    int fd;

    snprintf(path, cap, "%s/%s", dir, name);
    fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    memset(pg, fill, sizeof pg);
    for (size_t done = 0; done < size; done += PAGE)
        if (write(fd, pg, size - done < PAGE ? size - done : PAGE) < 0) { close(fd); return -1; }
    close(fd);
    return 0;
}

/* A shared mapping of a descriptor that is not open for writing can never become writable: mprotect refuses (EACCES), and
 * the file and other mappings of it keep their bytes. Private mappings and writable descriptors are unaffected. */
static void mprotect_max_rights(void) {
    char path[96];
    CHECK(make_file("sec_h1", 2 * PAGE, 'A', path, sizeof path) == 0);

    int ro = open(path, O_RDONLY);
    CHECK(ro >= 0);
    char *other = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, ro, 0);        /* another reader of the same pages */
    CHECK(other != MAP_FAILED);
    CHECK(other[0] == 'A');

    char *s = mmap(NULL, 2 * PAGE, PROT_READ, MAP_SHARED, ro, 0);
    CHECK(s != MAP_FAILED);
    CHECK(s[0] == 'A');                                                   /* the first page is present before the mprotect */
    errno = 0;
    CHECK(mprotect(s, 2 * PAGE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);
    CHECK(mprotect(s + PAGE, PAGE, PROT_READ | PROT_WRITE) == -1 && errno == EACCES);   /* a part of it as well */
    CHECK(mprotect(s, 2 * PAGE, PROT_READ) == 0);                         /* the rights it has are fine */
    CHECK(mprotect(s, 2 * PAGE, PROT_NONE) == 0 && mprotect(s, 2 * PAGE, PROT_READ) == 0);
    CHECK(s[0] == 'A' && other[0] == 'A');
    munmap(s, 2 * PAGE);

    char *p = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, ro, 0);          /* private: write rights are fine, the copy is ours */
    CHECK(p != MAP_FAILED);
    CHECK(mprotect(p, PAGE, PROT_READ | PROT_WRITE) == 0);
    p[0] = 'Z';
    CHECK(p[0] == 'Z' && other[0] == 'A');
    munmap(p, PAGE);

    unsigned char c = 0;
    CHECK(pread(ro, &c, 1, 0) == 1 && c == 'A');                         /* the file was never written */
    munmap(other, PAGE);
    close(ro);

    int rw = open(path, O_RDWR);                                          /* a descriptor that may write: mprotect may add write */
    CHECK(rw >= 0);
    char *w = mmap(NULL, PAGE, PROT_READ, MAP_SHARED, rw, 0);
    CHECK(w != MAP_FAILED);
    CHECK(mprotect(w, PAGE, PROT_READ | PROT_WRITE) == 0);
    w[1] = 'B';
    CHECK(msync(w, PAGE, MS_SYNC) == 0);
    CHECK(pread(rw, &c, 1, 1) == 1 && c == 'B');
    munmap(w, PAGE);
    close(rw);
    unlink(path);
}

int main(int argc, char **argv) {
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(mprotect_max_rights);
    REPORT("sec_regress");
}
