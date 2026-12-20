/* File and directory applets: cat dd cp mv rm mkdir rmdir touch pwd sync */

#include "cb.h"
#include <libc/time.h>
#include <libc/syscall.h>
#include <libc/limits.h>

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

static int cat_n, cat_b, cat_s, cat_E, cat_T, cat_v;
static unsigned long cat_line;
static int cat_at_bol = 1, cat_blank_run;

/* cat with options: numbering and showing non-printing characters, GNU's formats. */
static int cat_fancy(int fd, const char *name) {
    static char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof buf);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return cb_err(NULL, name);
        if (!n) return 0;
        for (ssize_t i = 0; i < n; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (cat_at_bol) {
                if (c == '\n') {
                    if (cat_s && cat_blank_run) continue;       /* squeeze runs of empty lines */
                    cat_blank_run = 1;
                } else cat_blank_run = 0;
                if (cat_n && !(cat_b && c == '\n')) cb_printf("%6lu\t", ++cat_line);
                cat_at_bol = 0;
            }
            if (c == '\n') {
                if (cat_E) cb_outc('$');
                cb_outc('\n');
                cat_at_bol = 1;
                continue;
            }
            if (c == '\t' && cat_T) { cb_outs("^I"); continue; }
            if (cat_v && c != '\t') {
                if (c >= 128) { cb_outs("M-"); c -= 128; }
                if (c < 32) { cb_outc('^'); cb_outc(c + 64); continue; }
                if (c == 127) { cb_outs("^?"); continue; }
            }
            cb_outc(c);
        }
    }
}

int cat_main(int argc, char **argv) {
    static const struct cb_longopt longs[] = {
        { "number", 0, 'n' }, { "number-nonblank", 0, 'b' }, { "squeeze-blank", 0, 's' }, { "show-ends", 0, 'E' },
        { "show-tabs", 0, 'T' }, { "show-nonprinting", 0, 'v' }, { "show-all", 0, 'A' }, { NULL, 0, 0 },
    };
    int rc = 0, c;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "nbsETvAetu", longs)) != -1) {
        switch (c) {
        case 'n': cat_n = 1; break;
        case 'b': cat_n = cat_b = 1; break;
        case 's': cat_s = 1; break;
        case 'E': cat_E = 1; break;
        case 'T': cat_T = 1; break;
        case 'v': cat_v = 1; break;
        case 'A': cat_v = cat_E = cat_T = 1; break;
        case 'e': cat_v = cat_E = 1; break;
        case 't': cat_v = cat_T = 1; break;
        case 'u': break;
        default:
            fputs("Try 'cat --help' for more information.\n", stderr);
            return 1;
        }
    }
    int fancy = cat_n || cat_s || cat_E || cat_T || cat_v;
    static char *dash[] = { "-" };
    char **files = cb_optind < argc ? argv + cb_optind : dash;
    int nf = cb_optind < argc ? argc - cb_optind : 1;
    for (int i = 0; i < nf; i++) {
        int fd = strcmp(files[i], "-") ? open(files[i], O_RDONLY) : 0;
        if (fd < 0) { cb_flush(); rc = cb_err(NULL, files[i]); continue; }
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            cb_flush();
            fprintf(stderr, "cat: %s: Is a directory\n", files[i]);
            rc = 1;
        } else if (fancy) {
            if (cat_fancy(fd, files[i])) rc = 1;
        } else {
            cb_flush();
            if (cat_fd(fd, files[i])) rc = 1;
        }
        if (fd) close(fd);
    }
    if (cb_out_failed()) return 1;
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

/* Days since 1970-01-01 of a proleptic Gregorian date (Howard Hinnant's days_from_civil). */
static long days_from_civil(long y, unsigned m, unsigned d) {
    y -= m <= 2;
    long era = (y >= 0 ? y : y - 399) / 400;
    unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long)doe - 719468;
}

/* touch -d: "@SECONDS", "YYYY-MM-DD", "YYYY-MM-DD HH:MM[:SS]" (also with T), UTC. -t: [[CC]YY]MMDDhhmm[.ss]. */
static int parse_when(const char *s, int stamp, long *out) {
    long y, mo, d, h = 0, mi = 0, sec = 0;
    if (!stamp && s[0] == '@') {
        char *e;
        *out = strtol(s + 1, &e, 10);
        return *e ? -1 : 0;
    }
    if (stamp) {
        char digits[16];
        const char *dot = strchr(s, '.');
        size_t n = dot ? (size_t)(dot - s) : strlen(s);
        if ((n != 8 && n != 10 && n != 12) || n >= sizeof digits) return -1;
        memcpy(digits, s, n);
        digits[n] = 0;
        for (size_t i = 0; i < n; i++) if (!isdigit((unsigned char)digits[i])) return -1;
        long v[6];
        int k = 0;
        for (size_t i = 0; i < n; i += 2) v[k++] = (digits[i] - '0') * 10 + digits[i + 1] - '0';
        int base = 0;
        if (n == 12) y = v[0] * 100 + v[1], base = 2;
        else if (n == 10) y = v[0] < 69 ? 2000 + v[0] : 1900 + v[0], base = 1;
        else { time_t now = time(NULL); struct tm tm; gmtime_r(&now, &tm); y = tm.tm_year + 1900; }
        mo = v[base], d = v[base + 1], h = v[base + 2], mi = v[base + 3];
        if (dot) sec = strtol(dot + 1, NULL, 10);
    } else {
        char sep = 0;
        int got = 0;
        const char *p = s;
        char *e;
        y = strtol(p, &e, 10); if (*e != '-') return -1; p = e + 1;
        mo = strtol(p, &e, 10); if (*e != '-') return -1; p = e + 1;
        d = strtol(p, &e, 10); p = e;
        got = 3;
        if (*p == ' ' || *p == 'T') {
            sep = *p++;
            h = strtol(p, &e, 10); if (*e != ':') return -1; p = e + 1;
            mi = strtol(p, &e, 10); p = e;
            if (*p == ':') { sec = strtol(p + 1, &e, 10); p = e; }
            got = 5;
        }
        (void)sep;
        (void)got;
        if (*p) return -1;
    }
    if (mo < 1 || mo > 12 || d < 1 || d > 31 || h > 23 || mi > 59 || sec > 60) return -1;
    *out = days_from_civil(y, (unsigned)mo, (unsigned)d) * 86400 + h * 3600 + mi * 60 + sec;
    return 0;
}

int touch_main(int argc, char **argv) {
    int rc = 0, c, no_create = 0, set = 0, only_a = 0, only_m = 0;
    long when = 0;
    struct stat ref;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "acmd:t:r:", NULL)) != -1) {
        if (c == 'c') no_create = 1;
        else if (c == 'a') only_a = 1;
        else if (c == 'm') only_m = 1;
        else if (c == 'd' || c == 't') {
            if (parse_when(cb_optarg, c == 't', &when)) {
                fprintf(stderr, "touch: invalid date format '%s'\n", cb_optarg);
                return 1;
            }
            set = 1;
        } else if (c == 'r') {
            if (stat(cb_optarg, &ref) < 0) return cb_err("failed to get attributes of", cb_optarg);
            when = ref.st_mtime;
            set = 1;
        } else return 1;
    }
    if (cb_optind >= argc) return cb_usage("[-acm] [-d DATE | -t STAMP | -r FILE] FILE...");
    for (int i = cb_optind; i < argc; i++) {
        struct stat st;
        if (stat(argv[i], &st) < 0) {
            if (errno != ENOENT || no_create) { if (errno != ENOENT) rc = cb_err("cannot touch", argv[i]); continue; }
            int fd = open(argv[i], O_WRONLY | O_CREAT, 0644);
            if (fd < 0) { rc = cb_err("cannot touch", argv[i]); continue; }
            close(fd);
            if (!set) continue;
            stat(argv[i], &st);
        }
        if (!set && !only_a && !only_m) {           /* utime(path, NULL): both times to now */
            if (__syscall_ret(__SC3(SYS_UTIME, argv[i], 0, 0)) < 0) rc = cb_err("cannot touch", argv[i]);
            continue;
        }
        long t = set ? when : time(NULL), times[2];
        times[0] = only_m ? st.st_atime : t;
        times[1] = only_a ? st.st_mtime : t;
        if (__syscall_ret(__SC3(SYS_UTIME, argv[i], times, 0)) < 0) rc = cb_err("cannot touch", argv[i]);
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
