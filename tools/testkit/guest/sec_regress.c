/* Regression checks for the findings of the security audit (reports/security_audit.md). The same source runs on a Linux
 * host; every expectation here is Linux behaviour. */
#define _GNU_SOURCE
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <netinet/in.h>
#include <sys/auxv.h>
#include <sys/epoll.h>
#include <sys/mman.h>
#include <sys/socket.h>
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

/* A program whose second segment lies in the file far past the headers and at an offset that is not page aligned with its
 * address (so it is copied, not mapped from the page cache). Exec either refuses it (Linux) or loads exactly the file's
 * bytes there; it never shows anything else. */
static void elf_segment_bytes(void) {
    static const unsigned char code[] = {
        0xb8, 0x01, 0x00, 0x00, 0x00,           /* mov eax, 1 (write) */
        0xbf, 0x01, 0x00, 0x00, 0x00,           /* mov edi, 1 */
        0xbe, 0x00, 0x00, 0x50, 0x00,           /* mov esi, 0x500000 */
        0xba, 0x00, 0x01, 0x00, 0x00,           /* mov edx, 0x100 */
        0x0f, 0x05,                             /* syscall */
        0xb8, 0x3c, 0x00, 0x00, 0x00,           /* mov eax, 60 (exit) */
        0x31, 0xff,                             /* xor edi, edi */
        0x0f, 0x05,                             /* syscall */
    };
    static const unsigned long offsets[] = { 0x1010, 0x8010 };     /* inside the first 8 KiB, and past it */
    enum { SIZE = 64 * 1024, SEG = 0x100 };

    for (unsigned k = 0; k < sizeof offsets / sizeof offsets[0]; k++) {
        unsigned char *img = calloc(1, SIZE);
        Elf64_Ehdr *eh = (Elf64_Ehdr *)img;
        Elf64_Phdr *ph = (Elf64_Phdr *)(img + sizeof *eh);
        unsigned long off = offsets[k];
        char path[96];

        memcpy(eh->e_ident, ELFMAG, SELFMAG);
        eh->e_ident[EI_CLASS] = ELFCLASS64;
        eh->e_ident[EI_DATA] = ELFDATA2LSB;
        eh->e_ident[EI_VERSION] = EV_CURRENT;
        eh->e_type = ET_EXEC;
        eh->e_machine = EM_X86_64;
        eh->e_version = EV_CURRENT;
        eh->e_entry = 0x400000 + sizeof *eh + 2 * sizeof *ph;
        eh->e_phoff = sizeof *eh;
        eh->e_ehsize = sizeof *eh;
        eh->e_phentsize = sizeof *ph;
        eh->e_phnum = 2;
        ph[0] = (Elf64_Phdr){ .p_type = PT_LOAD, .p_flags = PF_R | PF_X, .p_offset = 0, .p_vaddr = 0x400000, .p_paddr = 0x400000,
                              .p_filesz = 0x100, .p_memsz = 0x100, .p_align = PAGE };
        ph[1] = (Elf64_Phdr){ .p_type = PT_LOAD, .p_flags = PF_R, .p_offset = off, .p_vaddr = 0x500000, .p_paddr = 0x500000,
                              .p_filesz = SEG, .p_memsz = SEG, .p_align = PAGE };
        memcpy(img + eh->e_entry - 0x400000, code, sizeof code);
        for (int i = 0; i < SEG; i++) img[off + i] = (unsigned char)(0x5a ^ i) | 1;

        snprintf(path, sizeof path, "%s/sec_h2_%u", dir, k);
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0755);
        CHECK(fd >= 0 && write(fd, img, SIZE) == SIZE);
        close(fd);

        int pfd[2];
        CHECK(pipe(pfd) == 0);
        pid_t pid = fork();
        if (pid == 0) {
            char *argv[] = { path, NULL }, *envp[] = { NULL };
            dup2(pfd[1], 1);
            close(pfd[0]);
            execve(path, argv, envp);
            _exit(127);
        }
        close(pfd[1]);
        unsigned char got[SEG];
        size_t n = 0;
        for (ssize_t r; n < sizeof got && (r = read(pfd[0], got + n, sizeof got - n)) > 0;) n += (size_t)r;
        close(pfd[0]);
        int status = 0;
        CHECK(waitpid(pid, &status, 0) == pid);
        if (n == SEG) {
            CHECK(memcmp(got, img + off, SEG) == 0);                       /* loaded: exactly the file's bytes */
            CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        } else {
            CHECK(n == 0);                                                 /* refused: nothing at all */
            CHECK(!WIFEXITED(status) || WEXITSTATUS(status) != 0);
        }
        unlink(path);
        free(img);
    }
}

/* mmap of an O_PATH descriptor is refused (EBADF), whatever access bits came with O_PATH. */
static void mmap_opath(void) {
    char path[96];
    CHECK(make_file("sec_m4", PAGE, 'M', path, sizeof path) == 0);
    int fds[2] = { open(path, O_PATH), open(path, O_PATH | O_RDWR) };

    for (int i = 0; i < 2; i++) {
        CHECK(fds[i] >= 0);
        errno = 0;
        void *p = mmap(NULL, PAGE, PROT_READ, MAP_PRIVATE, fds[i], 0);
        CHECK(p == MAP_FAILED && errno == EBADF);
        if (p != MAP_FAILED) munmap(p, PAGE);
        errno = 0;
        p = mmap(NULL, PAGE, PROT_READ | PROT_WRITE, MAP_SHARED, fds[i], 0);
        CHECK(p == MAP_FAILED && errno == EBADF);
        if (p != MAP_FAILED) munmap(p, PAGE);
        close(fds[i]);
    }
    unlink(path);
}

/* recvmsg with only empty buffers: either nothing to receive (Linux: EAGAIN) or no data; msg_name is a real sender or left
 * alone with msg_namelen 0, never other bytes. */
static void recvmsg_name(void) {
    for (int round = 0; round < 8; round++) {
        int s = socket(AF_INET, round & 1 ? SOCK_STREAM : SOCK_DGRAM, 0);
        CHECK(s >= 0);
        struct sockaddr_in from;
        char b;
        struct iovec iov = { &b, 0 };
        struct msghdr m;

        memset(&from, 0xAA, sizeof from);
        memset(&m, 0, sizeof m);
        m.msg_name = &from;
        m.msg_namelen = sizeof from;
        m.msg_iov = &iov;
        m.msg_iovlen = 1;
        ssize_t r = recvmsg(s, &m, MSG_DONTWAIT);
        CHECK(r == 0 || (r == -1 && (errno == EAGAIN || errno == ENOTCONN)));
        if (r == 0 && m.msg_namelen) {
            CHECK(m.msg_namelen == sizeof from && from.sin_family == AF_INET);
        } else {
            unsigned char *u = (unsigned char *)&from;
            int untouched = 1;
            for (size_t i = 0; i < sizeof from; i++) untouched &= u[i] == 0xAA;
            CHECK(untouched);
        }
        close(s);
    }
}

/* The vDSO and vvar pages are shared by every process. Whatever one process does to its own mapping of them (mprotect,
 * mremap, mremap together with the stack below, madvise), a process started afterwards sees the original vDSO bytes.
 * Linux lets mprotect succeed and gives the writer a private copy; Coal refuses: both keep the shared frames intact. */
static const char *self_path;

static int vdso_byte(void) {                                       /* byte 9 of the vDSO's ELF header: padding, unused */
    const unsigned char *v = (const unsigned char *)getauxval(AT_SYSINFO_EHDR);
    return v ? v[9] : -1;
}

static int helper(const char *mode) {                              /* runs in a child process; prints one line */
    unsigned char *v = (unsigned char *)getauxval(AT_SYSINFO_EHDR);
    if (!strcmp(mode, "peek")) { printf("%d\n", vdso_byte()); return 0; }
    if (!v) { printf("novdso\n"); return 0; }
    if (!strcmp(mode, "protect")) {
        int ok = 0;
        if (mprotect(v, PAGE, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) { v[9] ^= 0x5a; ok = 1; }
        if (mprotect(v - PAGE, PAGE, PROT_READ | PROT_WRITE) == 0) { v[-PAGE] ^= 0x5a; ok |= 2; }   /* vvar, just below on Coal */
        printf("protect %d\n", ok);
    } else if (!strcmp(mode, "move") || !strcmp(mode, "merge")) {
        unsigned char *from = !strcmp(mode, "move") ? v : v - 2 * PAGE;       /* merge: stack page, vvar, vdso */
        size_t len = !strcmp(mode, "move") ? PAGE : 3 * PAGE;
        unsigned char *to = mremap(from, len, len, MREMAP_MAYMOVE);
        int wrote = 0;
        if (to != MAP_FAILED && mprotect(to, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
            to[len - PAGE + 9] ^= 0x5a;                            /* the vDSO page's byte, wherever it went */
            wrote = 1;
        }
        printf("%s %d %d\n", mode, to != MAP_FAILED, wrote);
    } else if (!strcmp(mode, "zap")) {
        printf("zap %d\n", madvise(v, PAGE, MADV_DONTNEED));
    }
    return 0;
}

static int run_helper(const char *mode, char *out, size_t cap) {
    int pfd[2];
    if (pipe(pfd)) return -1;
    pid_t pid = fork();
    if (pid == 0) {
        char *argv[] = { (char *)self_path, "--helper", (char *)mode, NULL }, *envp[] = { NULL };
        dup2(pfd[1], 1);
        close(pfd[0]);
        execve(self_path, argv, envp);
        _exit(127);
    }
    close(pfd[1]);
    size_t n = 0;
    for (ssize_t r; n + 1 < cap && (r = read(pfd[0], out + n, cap - 1 - n)) > 0;) n += (size_t)r;
    out[n] = 0;
    close(pfd[0]);
    int status = 0;
    waitpid(pid, &status, 0);
    return status;
}

static void vdso_shared_frames(void) {
    char out[64];
    int before = vdso_byte();
    if (before < 0) { printf("  (no vDSO: skipped)\n"); return; }

    unsigned char *v = (unsigned char *)getauxval(AT_SYSINFO_EHDR);
    errno = 0;
    int r = mprotect(v, PAGE, PROT_READ | PROT_WRITE);              /* in this process: refused, or a private copy */
    CHECK(r == 0 || errno == EACCES || errno == EINVAL);     /* EINVAL: hosts that refuse it outright */
    if (r == 0) mprotect(v, PAGE, PROT_READ | PROT_EXEC);

    static const char *const modes[] = { "protect", "move", "merge", "zap" };
    for (unsigned i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        CHECK(run_helper(modes[i], out, sizeof out) == 0);
        CHECK(!strncmp(out, modes[i], strlen(modes[i])) || !strcmp(out, "novdso\n"));
        CHECK(run_helper("peek", out, sizeof out) == 0);
        CHECK(atoi(out) == before);                                 /* a new process: the original bytes */
        CHECK(vdso_byte() == before);                               /* and this one too */
    }
}

/* epoll sets that watch each other are refused (ELOOP), however the loop is closed, and so is nesting deeper than Linux
 * allows (a chain of more than five sets), whether the chain is built from the top or from the bottom. */
static int ep_add(int ep, int fd) {
    struct epoll_event ev = { .events = EPOLLIN };
    return epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
}

static void epoll_loops(void) {
    struct epoll_event out[4];
    int a = epoll_create1(0), b = epoll_create1(0), c = epoll_create1(0);
    CHECK(a >= 0 && b >= 0 && c >= 0);
    errno = 0;
    CHECK(ep_add(a, a) == -1 && errno == EINVAL);
    CHECK(ep_add(a, b) == 0);
    errno = 0;
    CHECK(ep_add(b, a) == -1 && errno == ELOOP);                    /* a two-set loop */
    CHECK(ep_add(b, c) == 0);
    errno = 0;
    CHECK(ep_add(c, a) == -1 && errno == ELOOP);                    /* a three-set loop */
    int d = dup(a);
    errno = 0;
    CHECK(ep_add(c, d) == -1 && errno == ELOOP);                    /* the same set under another descriptor */
    close(d);
    CHECK(epoll_wait(a, out, 4, 0) >= 0);                           /* returns: nothing is stuck */
    close(b);                                                       /* a still names it; a later wait must not trip on it */
    CHECK(epoll_wait(a, out, 4, 0) >= 0);
    close(a);
    close(c);

    int e[7], f[7], top = 0, bottom = 0;
    for (int i = 0; i < 7; i++) { e[i] = epoll_create1(0); f[i] = epoll_create1(0); }
    for (int i = 0; i < 6; i++) if (ep_add(e[i], e[i + 1]) == 0) top++; else break;     /* from the top */
    for (int i = 5; i >= 0; i--) if (ep_add(f[i], f[i + 1]) == 0) bottom++; else break; /* from the bottom */
    printf("  nesting accepted: %d from the top, %d from the bottom\n", top, bottom);
    CHECK(top == 4);                                                /* five sets in a chain, as on Linux (EP_MAX_NESTS 4) */
    CHECK(top == bottom);
    CHECK(epoll_wait(e[0], out, 4, 0) >= 0);
    for (int i = 0; i < 7; i++) { close(e[i]); close(f[i]); }
}

/* A raw ICMP socket sees every ICMP packet the system gets: only root may open one (Linux: CAP_NET_RAW). */
static void raw_icmp_needs_root(void) {
    if (geteuid() == 0) {
        int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        CHECK(fd >= 0);
        if (fd >= 0) close(fd);
    }
    pid_t kid = fork();
    if (kid == 0) {
        if (geteuid() == 0 && setuid(65534) != 0) _exit(2);
        errno = 0;
        int fd = socket(AF_INET, SOCK_RAW, IPPROTO_ICMP);
        _exit(fd < 0 && errno == EPERM ? 0 : 1);
    }
    int st = 0;
    CHECK(kid > 0 && waitpid(kid, &st, 0) == kid && WIFEXITED(st) && WEXITSTATUS(st) == 0);
}

int main(int argc, char **argv) {
    self_path = argv[0];
    if (argc > 2 && !strcmp(argv[1], "--helper")) { setvbuf(stdout, NULL, _IONBF, 0); return helper(argv[2]); }
    if (argc > 1) snprintf(dir, sizeof dir, "%s", argv[1]);
    setvbuf(stdout, NULL, _IONBF, 0);
    RUN(mprotect_max_rights);
    RUN(elf_segment_bytes);
    RUN(mmap_opath);
    RUN(recvmsg_name);
    RUN(vdso_shared_frames);
    RUN(epoll_loops);
    RUN(raw_icmp_needs_root);
    REPORT("sec_regress");
}
