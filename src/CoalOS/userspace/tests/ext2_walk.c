/* Writes or lists a file tree in a canonical text form, so that another reader of the same disk (debugfs on the host,
 * or this program in Coal on a host-made image) can be compared line by line.
 *   ext2_walk gen ROOT SEED   create a seeded tree below ROOT, then list it
 *   ext2_walk list ROOT       list the tree below ROOT
 * Line: "P path type perm size crc|target", sorted by path. type is d, f or l; perm is octal, "-" for links; size and crc
 * are "-" for directories; crc is FNV-1a of the content. */

#include <libc/dirent.h>
#include <libc/fcntl.h>
#include <libc/stdint.h>
#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/sys/stat.h>
#include <libc/syscall.h>
#include <libc/unistd.h>

#define MAXLINES 4096
#define LINELEN  640

static char (*g_lines)[LINELEN];
static int g_n;
static uint64_t g_rng;

static unsigned rnd(unsigned n) {
    g_rng ^= g_rng << 13;
    g_rng ^= g_rng >> 7;
    g_rng ^= g_rng << 17;
    return (unsigned)((g_rng >> 11) % n);
}

static unsigned char gen_byte(unsigned seed, long i) { return (unsigned char)((unsigned)i * 2654435761u >> 13 ^ seed ^ (unsigned)(i >> 9)); }

static int write_file(const char *path, unsigned seed, long size, long hole_at, unsigned mode) {
    static unsigned char buf[8192];
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);

    if (fd < 0) return -1;
    for (long off = 0; off < size; ) {
        long n = size - off < (long)sizeof buf ? size - off : (long)sizeof buf;

        if (hole_at >= 0 && off >= hole_at && off < hole_at + 3 * 4096) { off += n; continue; }      /* left unwritten */
        for (long i = 0; i < n; i++) buf[i] = gen_byte(seed, off + i);
        if (__sc(SYS_PWRITE64, fd, (long)buf, n, off, 0) != n) { close(fd); return -1; }
        off += n;
    }
    if (size && __sc(SYS_FTRUNCATE, fd, size, 0, 0, 0)) { close(fd); return -1; }
    if (close(fd)) return -1;
    return chmod(path, mode);
}

static int generate(const char *root, unsigned seed) {
    static const long sizes[] = { 0, 1, 100, 1023, 1024, 4095, 4096, 4097, 12 * 1024, 12 * 4096 + 5, 50000, 300000, 1100000 };
    static const unsigned modes[] = { 0644, 0600, 0755, 04755, 0444, 02644 };
    char p[300], q[300], t[240];
    int bad = 0;

    g_rng = 0x9e3779b97f4a7c15ull ^ ((uint64_t)seed << 17) ^ seed;
    rnd(2);
    mkdir(root, 0755);
    for (int d = 0; d < 4; d++) {
        snprintf(p, sizeof p, "%s/d%d", root, d);
        bad += mkdir(p, d == 3 ? 0700 : 0755) != 0;
        snprintf(q, sizeof q, "%s/d%d/sub", root, d);
        bad += mkdir(q, 0755) != 0;
    }
    for (int i = 0; i < 70; i++) {
        long size = sizes[rnd(sizeof sizes / sizeof sizes[0])];
        long hole = size > 5 * 4096 && rnd(3) == 0 ? 2 * 4096 : -1;

        snprintf(p, sizeof p, "%s/d%u/%s/f%d", root, rnd(4), rnd(2) ? "sub" : ".", i);
        if (strstr(p, "/./")) { snprintf(q, sizeof q, "%s/d%u/f%d", root, rnd(4), i); strcpy(p, q); }
        bad += write_file(p, seed + (unsigned)i, size, hole, modes[rnd(sizeof modes / sizeof modes[0])]) != 0;
    }
    snprintf(p, sizeof p, "%s/big_sparse", root);
    {
        int fd = open(p, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        unsigned char b[100];

        for (int i = 0; i < 100; i++) b[i] = gen_byte(seed, i);
        bad += fd < 0 || __sc(SYS_PWRITE64, fd, (long)b, 100, (long)(12 + 1024 + 5) * 4096, 0) != 100;
        if (fd >= 0) close(fd);
    }
    snprintf(p, sizeof p, "%s/many", root);
    bad += mkdir(p, 0755) != 0;
    for (int i = 0; i < 300; i++) {
        snprintf(q, sizeof q, "%s/many/entry_with_a_longish_name_%04d", root, i);
        bad += write_file(q, seed + 1000u + (unsigned)i, i % 7, -1, 0644) != 0;
    }
    memset(t, 'n', 200);
    t[200] = 0;
    snprintf(p, sizeof p, "%s/many/%s", root, t);
    bad += write_file(p, seed, 10, -1, 0644) != 0;
    snprintf(p, sizeof p, "%s/fast_link", root);
    bad += symlink("d0/f0", p) != 0;
    memset(t, 'a', 150);
    t[150] = 0;
    snprintf(p, sizeof p, "%s/slow_link", root);
    bad += symlink(t, p) != 0;
    snprintf(p, sizeof p, "%s/d1/f1", root);
    snprintf(q, sizeof q, "%s/hard_a", root);
    if (access(p, F_OK) == 0) bad += link(p, q) != 0;
    snprintf(q, sizeof q, "%s/d2/hard_b", root);
    if (access(p, F_OK) == 0) bad += link(p, q) != 0;
    sync();
    return bad;
}

static unsigned file_crc(const char *path, long *size) {
    static unsigned char buf[8192];
    unsigned h = 2166136261u;
    int fd = open(path, O_RDONLY);
    long n;

    *size = 0;
    if (fd < 0) return 0;
    while ((n = read(fd, buf, sizeof buf)) > 0) {
        for (long i = 0; i < n; i++) h = (h ^ buf[i]) * 16777619u;
        *size += n;
    }
    close(fd);
    return h;
}

static int cmp(const void *a, const void *b) { return strcmp((const char *)a, (const char *)b); }

static void walk(const char *root, const char *rel) {
    char dir[400];
    DIR *d;
    struct dirent *e;

    snprintf(dir, sizeof dir, "%s%s%s", root, rel[0] ? "/" : "", rel);
    d = opendir(dir);
    if (!d) return;
    while ((e = readdir(d))) {
        char r[400], full[800], target[300];
        struct stat st;

        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..") || !strcmp(e->d_name, "lost+found")) continue;
        snprintf(r, sizeof r, "%s%s%s", rel, rel[0] ? "/" : "", e->d_name);
        snprintf(full, sizeof full, "%s/%s", root, r);
        if (lstat(full, &st) || g_n >= MAXLINES) continue;
        if (S_ISDIR(st.st_mode)) {
            snprintf(g_lines[g_n++], LINELEN, "P %s d %o - -", r, (unsigned)(st.st_mode & 07777));
            walk(root, r);
        } else if (S_ISLNK(st.st_mode)) {
            ssize_t n = readlink(full, target, sizeof target - 1);

            target[n > 0 ? n : 0] = 0;
            snprintf(g_lines[g_n++], LINELEN, "P %s l - - %s", r, target);
        } else if (S_ISREG(st.st_mode)) {
            long size;
            unsigned crc = file_crc(full, &size);

            snprintf(g_lines[g_n++], LINELEN, "P %s f %o %ld %08x", r, (unsigned)(st.st_mode & 07777), size, crc);
        }
    }
    closedir(d);
}

int main(int argc, char **argv) {
    int bad = 0;

    if (argc < 3) { printf("usage: ext2_walk gen ROOT SEED | list ROOT\n"); return 2; }
    if (!strcmp(argv[1], "gen") && argc > 3) bad = generate(argv[2], (unsigned)atoi(argv[3]));
    g_lines = malloc((size_t)MAXLINES * LINELEN);
    if (!g_lines) return 1;
    walk(argv[2], "");
    qsort(g_lines, (size_t)g_n, LINELEN, cmp);
    for (int i = 0; i < g_n; i++) printf("%s\n", g_lines[i]);
    printf("ext2_walk: %d entries, %d failed\n", g_n, bad);
    return bad != 0;
}
