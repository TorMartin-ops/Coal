/* Checks a mounted file system against a manifest (see ext2_verify_core.h) and walks the tree below ROOT.
 * usage: ext2_verify MANIFEST ROOT */

#include <libc/fcntl.h>
#include <libc/stdarg.h>
#include <libc/stdio.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/syscall.h>
#include <libc/unistd.h>

#define vf_fmt snprintf
#define vf_say printf
#define vf_strcmp strcmp
#define vf_strlen strlen
#define vf_strncmp strncmp
static int vf_open(const char *p, int fl) { return open(p, fl); }
static int vf_close(int fd) { return close(fd); }
static long vf_pread(int fd, void *b, unsigned long n, long off) { return __sc(SYS_PREAD64, fd, (long)b, (long)n, off, 0); }
static int vf_getdents(int fd, void *b, unsigned long n) { return (int)__sc(SYS_GETDENTS64, fd, (long)b, (long)n, 0, 0); }

#include "ext2_verify_core.h"

static int vf_lstat(const char *p, struct vf_stat *o) {
    struct stat st;

    if (lstat(p, &st)) return -1;
    o->mode = st.st_mode;
    o->size = st.st_size;
    return 0;
}

int main(int argc, char **argv) {
    static char text[1 << 16];
    int fd;
    long n;

    if (argc < 3) { printf("usage: ext2_verify MANIFEST ROOT\n"); return 2; }
    fd = open(argv[1], O_RDONLY);
    n = fd >= 0 ? read(fd, text, sizeof text - 1) : -1;
    if (n < 0) { printf("ext2_verify: cannot read %s\n", argv[1]); return 1; }
    text[n] = 0;
    close(fd);
    return vf_check(text, argv[2]) != 0;
}
