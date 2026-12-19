/* File and directory applets: ls cat dd cp mv rm mkdir rmdir touch pwd sync */

#include "cb.h"
#include <libc/time.h>
#include <libc/syscall.h>
#include <libc/limits.h>

/* --- ls --- */

static int ls_long, ls_all, ls_one, ls_recursive, ls_self, ls_human;

static int cmp_names(const void *a, const void *b) {
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void print_long(const char *name, const struct stat *st) {
    char mode[11] = "----------";
    unsigned m = st->st_mode;
    mode[0] = S_ISDIR(m) ? 'd' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISLNK(m) ? 'l' : '-';
    for (int i = 0; i < 9; i++)
        if (m & (0400u >> i)) mode[1 + i] = "rwx"[i % 3];
    time_t t = st->st_mtime, now = time(NULL);
    struct tm tm;
    char when[24];
    gmtime_r(&t, &tm);
    strftime(when, sizeof when, (t > now || now - t > 182 * 86400L) ? "%b %e  %Y" : "%b %e %H:%M", &tm);
    char who[2][12];
    snprintf(who[0], sizeof who[0], st->st_uid ? "%u" : "root", st->st_uid);
    snprintf(who[1], sizeof who[1], st->st_gid ? "%u" : "root", st->st_gid);
    char size[24];
    unsigned long long b = (unsigned long long)st->st_size;
    int unit = 0;
    while (ls_human && (b >> (10 * unit)) >= 1024 && unit < 6) unit++;
    if (!unit) {
        snprintf(size, sizeof size, "%llu", b);
    } else {                                    /* like GNU -h: rounded up, one decimal below ten units */
        unsigned long long one = 1ull << (10 * unit), tenths = (b * 10 + one - 1) / one;
        if (tenths < 100) snprintf(size, sizeof size, "%llu.%llu%c", tenths / 10, tenths % 10, "KMGTPE"[unit - 1]);
        else snprintf(size, sizeof size, "%llu%c", (b + one - 1) / one, "KMGTPE"[unit - 1]);
    }
    printf("%s %3lu %-5s %-5s %8s %s %s\n", mode, (unsigned long)st->st_nlink, who[0], who[1], size, when, name);
}

/* Prints names in columns on a terminal, one per line otherwise. */
static void print_names(char **v, int n) {
    int w = 0, cols = 1;
    if (!ls_one && isatty(1)) {
        for (int i = 0; i < n; i++) if ((int)strlen(v[i]) > w) w = (int)strlen(v[i]);
        cols = 80 / (w + 2);
        if (cols < 1) cols = 1;
    }
    int rows = (n + cols - 1) / cols;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols && r + c * rows < n; c++) {
            const char *s = v[r + c * rows];
            if (r + (c + 1) * rows < n) printf("%-*s", w + 2, s);
            else printf("%s", s);
        }
        putchar('\n');
    }
}

/* Lists one directory; with -R also the directories in it, each under a "path:" heading as GNU ls prints them
 * (symbolic links to directories are not followed). */
static int ls_dir(const char *path) {
    int n, rc = 0;
    char **v = cb_list_dir(path, &n);
    if (!v) return 2 * cb_err("cannot open directory", path);
    if (ls_all) {
        v = realloc(v, (size_t)(n + 2) * sizeof *v);
        v[n++] = strdup(".");
        v[n++] = strdup("..");
    }
    int k = 0;
    for (int i = 0; i < n; i++) {
        if (!ls_all && v[i][0] == '.') free(v[i]);
        else v[k++] = v[i];
    }
    qsort(v, (size_t)k, sizeof *v, cmp_names);
    if (!ls_long) {
        print_names(v, k);
    } else {
        for (int i = 0; i < k; i++) {
            char *full = cb_join(path, v[i]);
            struct stat st;
            if (lstat(full, &st) == 0) print_long(v[i], &st);
            else cb_err("cannot access", full);
            free(full);
        }
    }
    for (int i = 0; ls_recursive && i < k; i++) {
        char *full = cb_join(path, v[i]);
        struct stat st;
        if (strcmp(v[i], ".") && strcmp(v[i], "..") && lstat(full, &st) == 0 && S_ISDIR(st.st_mode)) {
            printf("\n%s:\n", full);
            if (ls_dir(full)) rc = 2;
        }
        free(full);
    }
    cb_free_names(v, k);
    return rc;
}

int ls_main(int argc, char **argv) {
    int c, rc = 0;
    while ((c = getopt(argc, argv, "la1Rdh")) != -1) {
        if (c == 'l') ls_long = 1;
        else if (c == 'a') ls_all = 1;
        else if (c == '1') ls_one = 1;
        else if (c == 'R') ls_recursive = 1;
        else if (c == 'd') ls_self = 1;
        else if (c == 'h') ls_human = 1;
        else return cb_usage("[-la1Rdh] [FILE...]"), 2;
    }
    const char *here[] = { "." };
    int nargs = argc - optind;
    if (!nargs) {                               /* no operand means ".", also for -d and for the heading of -R */
        argv = (char **)here - optind;
        argc = optind + 1;
    }

    /* files first, then directories, like GNU ls */
    int first = 1;
    for (int pass = 0; pass < 2; pass++) {
        for (int i = optind; i < argc; i++) {
            struct stat st;
            if (lstat(argv[i], &st) < 0) {
                if (!pass) rc = 2 * cb_err("cannot access", argv[i]);
                continue;
            }
            if ((S_ISDIR(st.st_mode) && !ls_self) != pass) continue;
            if (!pass) {
                if (ls_long) print_long(argv[i], &st);
                else puts(argv[i]);
            } else {
                if (nargs > 1 || ls_recursive) printf("%s%s:\n", first ? "" : "\n", argv[i]);
                if (ls_dir(argv[i])) rc = 2;
            }
            first = 0;
        }
    }
    return rc;
}

/* --- cat --- */

static char iobuf[4096];

static int cat_fd(int fd, const char *name) {
    ssize_t n;
    while ((n = read(fd, iobuf, sizeof iobuf)) != 0) {
        if (n < 0) {
            if (errno == EINTR) continue;
            return cb_err(NULL, name);
        }
        if (cb_write_all(1, iobuf, (size_t)n) < 0) {
            fprintf(stderr, "cat: write error: %s\n", strerror(errno));
            exit(1);
        }
    }
    return 0;
}

int cat_main(int argc, char **argv) {
    int rc = 0;
    if (argc < 2) return cat_fd(0, "-");
    for (int i = 1; i < argc; i++) {
        int fd = strcmp(argv[i], "-") ? open(argv[i], O_RDONLY) : 0;
        if (fd < 0) { rc = cb_err(NULL, argv[i]); continue; }
        if (cat_fd(fd, argv[i])) rc = 1;
        if (fd) close(fd);
    }
    return rc;
}

/* --- dd --- */

/* A dd number: digits and an optional unit (c 1, w 2, b 512, k or K 1024, M, G, also written KiB...; kB, MB and GB are
 * the decimal ones). -1 when it is not a number or does not fit. */
static long long dd_number(const char *s) {
    char *end;
    unsigned long long v = strtoull(s, &end, 10), mul = 1, step = 1024;
    if (!isdigit(*s)) return -1;
    if (*end == 'c' || *end == 'w' || *end == 'b') {
        mul = *end == 'c' ? 1 : *end == 'w' ? 2 : 512;
        end++;
    } else if (*end && strchr("kKMG", *end)) {
        int power = *end == 'M' ? 2 : *end == 'G' ? 3 : 1;
        end++;
        if (*end == 'B') step = 1000, end++;
        else if (end[0] == 'i' && end[1] == 'B') end += 2;
        while (power--) mul *= step;
    }
    return *end || v > (unsigned long long)LLONG_MAX / mul ? -1 : (long long)(v * mul);
}

/* One block of input: a single read, or with iflag=fullblock as many as it takes to fill it (a pipe returns less). */
static ssize_t dd_read(int fd, char *buf, size_t bs, int fullblock) {
    size_t have = 0;
    while (have < bs) {
        ssize_t n = read(fd, buf + have, bs - have);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        have += (size_t)n;
        if (n == 0 || !fullblock) break;
    }
    return (ssize_t)have;
}

int dd_main(int argc, char **argv) {
    const char *in = NULL, *out = NULL;
    long long bs = 512, count = -1, skip = 0, seek = 0;
    int notrunc = 0, sync_out = 0, quiet = 0, fullblock = 0, rc = 0;

    for (int i = 1; i < argc; i++) {
        const char *eq = strchr(argv[i], '='), *v = eq ? eq + 1 : "";
        size_t kl = eq ? (size_t)(eq - argv[i]) : 0;
        long long *num = NULL;
#define KEY(k) (kl == sizeof(k) - 1 && !memcmp(argv[i], k, kl))
        if (KEY("if")) in = v;
        else if (KEY("of")) out = v;
        else if (KEY("bs")) num = &bs;
        else if (KEY("count")) num = &count;
        else if (KEY("skip")) num = &skip;
        else if (KEY("seek")) num = &seek;
        else if (KEY("conv") || KEY("iflag") || KEY("status")) {
            for (const char *w = v; ; w += strcspn(w, ",") + 1) {             /* a comma-separated list of words */
                size_t wl = strcspn(w, ",");
#define WORD(k, word) (argv[i][0] == k && wl == sizeof(word) - 1 && !memcmp(w, word, wl))
                if (WORD('c', "notrunc")) notrunc = 1;
                else if (WORD('c', "fsync")) sync_out = 1;
                else if (WORD('i', "fullblock")) fullblock = 1;
                else if (WORD('s', "none") || WORD('s', "noxfer")) quiet = 1;
                else return fprintf(stderr, "dd: invalid argument '%.*s' for '%.*s'\n", (int)wl, w, (int)kl, argv[i]), 1;
#undef WORD
                if (!w[wl]) break;
            }
        } else {
            return fprintf(stderr, "dd: unrecognized operand '%s'\n", argv[i]), 1;
        }
#undef KEY
        if (num && ((*num = dd_number(v)) < 0 || (num == &bs && (!bs || bs > LONG_MAX / 2))))
            return fprintf(stderr, "dd: invalid number '%s'\n", v), 1;
    }
    if (skip > LLONG_MAX / bs || seek > LLONG_MAX / bs) return fprintf(stderr, "dd: offset too large\n"), 1;

    int ifd = in ? open(in, O_RDONLY) : 0;
    if (ifd < 0) return cb_err("cannot open", in);
    /* Like GNU dd: an output that is written from its start is emptied first; with seek= it is cut at that offset. */
    int ofd = out ? open(out, O_WRONLY | O_CREAT | (notrunc || seek ? 0 : O_TRUNC), 0666) : 1;
    if (ofd < 0) return cb_err("cannot open", out);
    char *buf = malloc((size_t)bs);
    if (!buf) return fprintf(stderr, "dd: no memory for a block of %lld bytes\n", bs), 1;
    if (skip && lseek(ifd, skip * bs, SEEK_CUR) < 0) {                        /* not seekable: read past the blocks */
        for (long long left = skip; left > 0; left--)
            if (dd_read(ifd, buf, (size_t)bs, 1) <= 0) break;
    }
    if (seek) {
        struct stat st;
        if (out && !notrunc && fstat(ofd, &st) == 0 && S_ISREG(st.st_mode) && __sc(SYS_FTRUNCATE, ofd, seek * bs, 0, 0, 0) < 0) {
            errno = EIO;
            return cb_err("cannot truncate", out);
        }
        if (lseek(ofd, seek * bs, SEEK_CUR) < 0) return cb_err("cannot seek in", out ? out : "standard output");
    }

    unsigned long long full_in = 0, part_in = 0, full_out = 0, part_out = 0, bytes = 0;
    while (count < 0 || full_in + part_in < (unsigned long long)count) {
        ssize_t n = dd_read(ifd, buf, (size_t)bs, fullblock);
        if (n < 0) { rc = cb_err("error reading", in ? in : "standard input"); break; }
        if (n == 0) break;
        if (n == bs) full_in++;
        else part_in++;
        if (cb_write_all(ofd, buf, (size_t)n) < 0) { rc = cb_err("error writing", out ? out : "standard output"); break; }
        if (n == bs) full_out++;
        else part_out++;
        bytes += (unsigned long long)n;
    }
    if (sync_out && fsync(ofd) < 0 && errno != EINVAL) rc = cb_err("cannot sync", out ? out : "standard output");
    if (out && close(ofd) < 0) rc = cb_err("error writing", out);
    if (!quiet)
        fprintf(stderr, "%llu+%llu records in\n%llu+%llu records out\n%llu bytes copied\n", full_in, part_in, full_out, part_out, bytes);
    free(buf);
    return rc;
}

/* --- cp / mv --- */

static int cp_recursive;

static int is_dir(const char *p) {
    struct stat st;
    return stat(p, &st) == 0 && S_ISDIR(st.st_mode);
}

static int copy_file(const char *src, const char *dst, unsigned mode) {
    int in = open(src, O_RDONLY);
    if (in < 0) return cb_err("cannot open", src);
    int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC, mode & 0777);
    if (out < 0) {
        close(in);
        return cb_err("cannot create regular file", dst);
    }
    int rc = 0;
    ssize_t n;
    while ((n = read(in, iobuf, sizeof iobuf)) > 0)
        if (cb_write_all(out, iobuf, (size_t)n) < 0) { rc = cb_err("error writing", dst); break; }
    if (n < 0) rc = cb_err("error reading", src);
    close(in);
    close(out);
    return rc;
}

static int copy_any(const char *src, const char *dst) {
    struct stat st;
    if (stat(src, &st) < 0) return cb_err("cannot stat", src);
    if (!S_ISDIR(st.st_mode)) return copy_file(src, dst, st.st_mode);
    if (!cp_recursive) {
        fprintf(stderr, "cp: -r not specified; omitting directory '%s'\n", src);
        return 1;
    }
    if (mkdir(dst, st.st_mode & 0777) < 0 && !(errno == EEXIST && is_dir(dst)))
        return cb_err("cannot create directory", dst);
    int n, rc = 0;
    char **v = cb_list_dir(src, &n);
    if (!v) return cb_err("cannot open directory", src);
    for (int i = 0; i < n; i++) {
        char *s = cb_join(src, v[i]), *d = cb_join(dst, v[i]);
        if (copy_any(s, d)) rc = 1;
        free(s);
        free(d);
    }
    cb_free_names(v, n);
    return rc;
}

static int move_any(const char *src, const char *dst) {
    if (rename(src, dst) == 0) return 0;
    fflush(stdout);
    fprintf(stderr, "mv: cannot move '%s' to '%s': %s\n", src, dst, strerror(errno));
    return 1;
}

/* Shared by cp and mv: SRC... DST, where DST must be a directory for several SRC. */
static int transfer(int argc, char **argv, int (*op)(const char *, const char *)) {
    if (argc - optind < 2) {
        fprintf(stderr, "%s: missing %s operand\n", prog, argc - optind ? "destination file" : "file");
        return 1;
    }
    const char *dst = argv[argc - 1];
    int dir = is_dir(dst), rc = 0;
    if (argc - optind > 2 && !dir) {
        fprintf(stderr, "%s: target '%s' is not a directory\n", prog, dst);
        return 1;
    }
    for (int i = optind; i < argc - 1; i++) {
        char *to = dir ? cb_join(dst, cb_base(argv[i])) : (char *)dst;
        if (op(argv[i], to)) rc = 1;
        if (dir) free(to);
    }
    return rc;
}

int cp_main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "rRa")) != -1) {
        if (c == '?') return 1;
        cp_recursive = 1;
    }
    return transfer(argc, argv, copy_any);
}

int mv_main(int argc, char **argv) {
    int c;
    while ((c = getopt(argc, argv, "f")) != -1)
        if (c == '?') return 1;
    return transfer(argc, argv, move_any);
}

/* --- rm / mkdir / rmdir --- */

static int rm_force, rm_recursive;

static int remove_path(const char *p) {
    struct stat st;
    if (lstat(p, &st) < 0) return rm_force && errno == ENOENT ? 0 : cb_err("cannot remove", p);
    if (!S_ISDIR(st.st_mode)) {
        if (unlink(p) == 0 || rm_force) return 0;
        return cb_err("cannot remove", p);
    }
    if (!rm_recursive) {
        errno = EISDIR;
        return cb_err("cannot remove", p);
    }
    int n, rc = 0;
    char **v = cb_list_dir(p, &n);
    if (!v) return rm_force ? 0 : cb_err("cannot remove", p);
    for (int i = 0; i < n; i++) {
        char *child = cb_join(p, v[i]);
        if (remove_path(child)) rc = 1;
        free(child);
    }
    cb_free_names(v, n);
    if (rc || rmdir(p) == 0) return rc;
    return rm_force ? 0 : cb_err("cannot remove", p);
}

int rm_main(int argc, char **argv) {
    int c, rc = 0;
    while ((c = getopt(argc, argv, "rRf")) != -1) {
        if (c == 'f') rm_force = 1;
        else if (c == '?') return 1;
        else rm_recursive = 1;
    }
    if (optind == argc) return rm_force ? 0 : cb_usage("[-rf] FILE...");
    for (int i = optind; i < argc; i++)
        if (remove_path(argv[i])) rc = 1;
    return rc;
}

static int make_parents(char *path) {
    for (char *s = path + 1; *s; s++) {
        if (*s != '/') continue;
        *s = 0;
        if (mkdir(path, 0755) < 0 && errno != EEXIST) {
            int rc = cb_err("cannot create directory", path);
            *s = '/';
            return rc;
        }
        *s = '/';
    }
    return 0;
}

int mkdir_main(int argc, char **argv) {
    int c, parents = 0, rc = 0;
    while ((c = getopt(argc, argv, "p")) != -1) {
        if (c == '?') return 1;
        parents = 1;
    }
    if (optind == argc) return cb_usage("[-p] DIRECTORY...");
    for (int i = optind; i < argc; i++) {
        if (parents && make_parents(argv[i])) { rc = 1; continue; }
        if (mkdir(argv[i], 0755) < 0 && !(parents && errno == EEXIST && is_dir(argv[i])))
            rc = cb_err("cannot create directory", argv[i]);
    }
    return rc;
}

int mkfifo_main(int argc, char **argv) {
    int rc = 0;

    if (argc < 2) return cb_usage("NAME...");
    for (int i = 1; i < argc; i++)
        if (mkfifo(argv[i], 0666) < 0) rc = cb_err("cannot create fifo", argv[i]);
    return rc;
}

int rmdir_main(int argc, char **argv) {
    int rc = 0;
    while (getopt(argc, argv, "") != -1) return 1;      /* no options; "--" ends them */
    if (optind == argc) return cb_usage("DIRECTORY...");
    for (int i = optind; i < argc; i++)
        if (rmdir(argv[i]) < 0) rc = cb_err("failed to remove", argv[i]);
    return rc;
}

/* --- touch / pwd / sync --- */

int touch_main(int argc, char **argv) {
    int rc = 0;
    if (argc < 2) return cb_usage("FILE...");
    for (int i = 1; i < argc; i++) {
        /* utime(path, NULL) sets the times to now; a missing file is created. */
        if (__syscall_ret(__SC3(SYS_UTIME, argv[i], 0, 0)) == 0 || errno != ENOENT) continue;
        int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
        if (fd < 0) rc = cb_err("cannot touch", argv[i]);
        else close(fd);
    }
    return rc;
}

int pwd_main(int argc, char **argv) {
    char buf[256];
    if (!getcwd(buf, sizeof buf)) return cb_err(NULL, "getcwd");
    puts(buf);
    return 0;
}

int sync_main(int argc, char **argv) {
    sync();
    return 0;
}
