/* grep: GNU grep's options and output formats for what agents run.
 *
 *   grep [-EFGiywxvcLlqsrRHhnbozZaIU] [-m N] [-A N] [-B N] [-C N | -N] [-e PAT]... [-f FILE]... PATTERN [FILE...]
 *   long forms of all of these, --include/--exclude/--exclude-dir=GLOB, --binary-files=TYPE, --color[=WHEN]
 *   (accepted; never colours), --label, --line-buffered, --no-ignore-case, --null, --null-data
 *
 * Patterns: regex.c (basic by default, -E extended, -F fixed strings). -P is refused with status 2.
 * Exit status: 0 a line was selected, 1 none, 2 an error (and no line selected under -q).
 * Speed: files are read in large blocks; a literal that every match must contain is searched for over the whole
 * block with memchr, and only the lines that contain it are matched in full. Nothing is allocated per line. */

#include "cb.h"
#include "regex.h"
#include <libc/dirent.h>

enum { O_INCLUDE = 256, O_EXCLUDE, O_EXCLUDE_DIR, O_BINARY_FILES, O_COLOR, O_LABEL, O_LINE_BUF, O_NO_ICASE };

static const struct cb_longopt longs[] = {
    { "extended-regexp", 0, 'E' }, { "fixed-strings", 0, 'F' }, { "basic-regexp", 0, 'G' }, { "perl-regexp", 0, 'P' },
    { "ignore-case", 0, 'i' }, { "no-ignore-case", 0, O_NO_ICASE }, { "invert-match", 0, 'v' },
    { "word-regexp", 0, 'w' }, { "line-regexp", 0, 'x' }, { "count", 0, 'c' }, { "files-with-matches", 0, 'l' },
    { "files-without-match", 0, 'L' }, { "quiet", 0, 'q' }, { "silent", 0, 'q' }, { "no-messages", 0, 's' },
    { "recursive", 0, 'r' }, { "dereference-recursive", 0, 'R' }, { "with-filename", 0, 'H' },
    { "no-filename", 0, 'h' }, { "line-number", 0, 'n' }, { "byte-offset", 0, 'b' }, { "only-matching", 0, 'o' },
    { "null-data", 0, 'z' }, { "null", 0, 'Z' }, { "text", 0, 'a' }, { "binary", 0, 'U' },
    { "max-count", 1, 'm' }, { "after-context", 1, 'A' }, { "before-context", 1, 'B' }, { "context", 1, 'C' },
    { "regexp", 1, 'e' }, { "file", 1, 'f' }, { "include", 1, O_INCLUDE }, { "exclude", 1, O_EXCLUDE },
    { "exclude-dir", 1, O_EXCLUDE_DIR }, { "binary-files", 1, O_BINARY_FILES }, { "color", 2, O_COLOR },
    { "colour", 2, O_COLOR }, { "label", 1, O_LABEL }, { "line-buffered", 0, O_LINE_BUF }, { NULL, 0, 0 },
};

#define USAGE "Usage: grep [OPTION]... PATTERNS [FILE]...\n"

static struct cb_re *re;
static struct cb_fixed must;
static int have_must, must_whole;
static int o_invert, o_count, o_list, o_list_without, o_quiet, o_silent, o_names, o_number, o_byte, o_only;
static int o_null, o_text, o_without_binary, o_recursive, o_deref;
static long o_max = -1, o_after, o_before;
static char eol = '\n';
static int rc = 1, had_error;
static const char *label = "(standard input)";
static char **includes, **excludes, **exclude_dirs;
static int nincludes, nexcludes, nexclude_dirs;

static void add_glob(char ***v, int *n, const char *g) {
    *v = realloc(*v, (size_t)(*n + 1) * sizeof **v);
    if (!*v) { fputs("grep: out of memory\n", stderr); exit(2); }
    (*v)[(*n)++] = (char *)g;
}

static int any_glob(char **v, int n, const char *name) {
    for (int i = 0; i < n; i++)
        if (pattern_match(v[i], name)) return 1;
    return 0;
}

/* --include/--exclude for a command-line file: the whole name or any part after a slash may match. */
static int suffix_glob(char **v, int n, const char *name) {
    for (const char *p = name; p; p = strchr(p, '/')) {
        while (*p == '/') p++;
        if (any_glob(v, n, p)) return 1;
        if (!*p) break;
    }
    return 0;
}

static int skip_file(const char *name, int command_line) {
    int (*m)(char **, int, const char *) = command_line ? suffix_glob : any_glob;
    const char *base = command_line ? name : cb_base(name);
    if (nexcludes && m(excludes, nexcludes, base)) return 1;
    if (nincludes && !m(includes, nincludes, base)) return 1;
    return 0;
}

static void error_msg(const char *path) {
    had_error = 1;
    if (!o_silent) {
        cb_flush();
        fprintf(stderr, "grep: %s: %s\n", path, strerror(errno));
    }
}

/* --- per-file state and output --- */

struct file {
    const char *name;
    long selected;                  /* selected lines so far */
    unsigned long long lineno;      /* number of the line being looked at (1-based once counted) */
    long last_printed;              /* line number of the last line printed, for "--" separators; -1 none */
    long after_left;                /* trailing context lines still to print */
    int binary, stop;
    /* before-context ring: copies of the last o_before lines */
    char **ring;
    size_t *ringlen;
    long ringn, ringhead;
    unsigned long long offset;      /* byte offset of the current line (-b) */
};

static int printed_any_group;

static void prefix(struct file *f, unsigned long long lineno, unsigned long long off, char sep) {
    if (o_names) {
        cb_outs(f->name);
        if (o_null) cb_outc(0);
        else cb_outc(sep);
    }
    if (o_number) { cb_outnum(lineno); cb_outc(sep); }
    if (o_byte) { cb_outnum(off); cb_outc(sep); }
}

static void separator_if_gap(struct file *f, unsigned long long lineno) {
    if ((o_after || o_before) && printed_any_group && (f->last_printed < 0 || (unsigned long long)f->last_printed + 1 < lineno))
        cb_outs("--\n");
}

static void print_line(struct file *f, const char *s, size_t n, unsigned long long lineno, unsigned long long off, char sep) {
    separator_if_gap(f, lineno);
    prefix(f, lineno, off, sep);
    cb_out(s, n);
    cb_outc(eol);
    f->last_printed = (long)lineno;
    printed_any_group = 1;
}

static void ring_push(struct file *f, const char *s, size_t n) {
    if (!o_before) return;
    long slot = (f->ringhead + f->ringn) % o_before;
    if (f->ringn == o_before) {
        slot = f->ringhead;
        f->ringhead = (f->ringhead + 1) % o_before;
    } else {
        f->ringn++;
    }
    f->ring[slot] = realloc(f->ring[slot], n ? n : 1);
    if (!f->ring[slot]) { fputs("grep: out of memory\n", stderr); exit(2); }
    memcpy(f->ring[slot], s, n);
    f->ringlen[slot] = n;
}

/* Does the line match (before -v)? */
static int line_matches(const char *s, size_t n) {
    if (have_must) {
        if (!cb_fixed_find(&must, s, n)) return 0;
        if (must_whole) return 1;
    }
    return cb_re_exec(re, s, n, 0, 0, NULL, 0) == 1;
}

static void print_matches(struct file *f, const char *s, size_t n, unsigned long long lineno, unsigned long long off) {
    size_t pos = 0, m[2];
    int eflags = 0;
    while (pos <= n && cb_re_exec(re, s, n, pos, eflags, m, 1) == 1) {
        if (m[1] == m[0]) {                     /* an empty match prints nothing; move on one byte */
            pos = m[1] + 1;
            continue;
        }
        prefix(f, lineno, off + m[0], ':');
        cb_out(s + m[0], m[1] - m[0]);
        cb_outc(eol);
        pos = m[1];
    }
    f->last_printed = (long)lineno;
    printed_any_group = 1;
}

/* One complete line; returns 0 to go on, 1 to stop reading this file. */
static int handle_line(struct file *f, const char *s, size_t n) {
    f->lineno++;
    int sel = line_matches(s, n) != o_invert;
    if (sel) {
        f->selected++;
        if (rc != 0) rc = 0;
        if (o_quiet) { cb_flush(); exit(0); }
        if (f->binary && !o_count && !o_list && !o_list_without) {
            if (o_without_binary) { f->selected--; return 1; }
            cb_flush();
            if (!o_silent || 1) fprintf(stderr, "grep: %s: binary file matches\n", f->name);
            return 1;
        }
        if (o_list || o_list_without) return 1;
        if (!o_count) {
            /* leading context */
            for (long k = 0; k < f->ringn; k++) {
                long slot = (f->ringhead + k) % o_before;
                unsigned long long ln = f->lineno - (unsigned long long)f->ringn + (unsigned long long)k;
                if ((long)ln > f->last_printed) print_line(f, f->ring[slot], f->ringlen[slot], ln, 0, '-');
            }
            f->ringn = f->ringhead = 0;
            if (o_only) {
                if (!o_invert) print_matches(f, s, n, f->lineno, f->offset);
            } else {
                print_line(f, s, n, f->lineno, f->offset, ':');
            }
            f->after_left = o_after;
        }
        if (o_max >= 0 && f->selected >= o_max) {
            if (o_count || !f->after_left) return 1;
            f->stop = 1;                                /* print the trailing context, then stop */
        }
    } else if (!o_count && f->after_left > 0) {
        f->after_left--;
        if (!o_only) print_line(f, s, n, f->lineno, f->offset, '-');
        if (f->stop && !f->after_left) return 1;
    } else {
        if (f->stop) return 1;
        ring_push(f, s, n);
    }
    return 0;
}

/* Searches the complete lines in s[0..n) (n ends just after a line end) the fast way: jumps from one occurrence of
 * the required literal to the next. Only for the plain cases: no -v, no context, no -o, no -b. */
static int fast_block(struct file *f, const char *s, size_t n) {
    const char *p = s, *end = s + n, *counted = s;
    while (p < end) {
        const char *hit = cb_fixed_find(&must, p, (size_t)(end - p));
        if (!hit) break;
        const char *ls = cb_memrchr(p, eol, (size_t)(hit - p));
        ls = ls ? ls + 1 : p;
        const char *le = cb_memchr(hit, eol, (size_t)(end - hit));
        if (!le) le = end;
        if (must_whole || cb_re_exec(re, ls, (size_t)(le - ls), 0, 0, NULL, 0) == 1) {
            if (o_number) {
                f->lineno += cb_count_byte(counted, eol, (size_t)(ls - counted));
                counted = ls;
            }
            f->selected++;
            if (rc != 0) rc = 0;
            if (o_quiet) { cb_flush(); exit(0); }
            if (f->binary && !o_count && !o_list && !o_list_without) {
                if (o_without_binary) { f->selected--; return 1; }
                cb_flush();
                fprintf(stderr, "grep: %s: binary file matches\n", f->name);
                return 1;
            }
            if (o_list || o_list_without) return 1;
            if (!o_count) {
                prefix(f, f->lineno + 1, 0, ':');
                cb_out(ls, (size_t)(le - ls));
                cb_outc(eol);
            }
            if (o_max >= 0 && f->selected >= o_max) return 1;
        }
        p = le < end ? le + 1 : end;
    }
    if (o_number) f->lineno += cb_count_byte(counted, eol, (size_t)(end - counted));
    return 0;
}

/* regular: a short read is the end of the file (as for regular files on Linux), which spares a read per file */
static void grep_fd_r(int fd, const char *name, int regular);
static void grep_fd(int fd, const char *name) { grep_fd_r(fd, name, 0); }

static void grep_fd_r(int fd, const char *name, int regular) {
    struct file f;
    memset(&f, 0, sizeof f);
    f.name = name;
    f.last_printed = -1;
    if (o_before) {
        f.ring = calloc((size_t)o_before, sizeof *f.ring);
        f.ringlen = calloc((size_t)o_before, sizeof *f.ringlen);
        if (!f.ring || !f.ringlen) { fputs("grep: out of memory\n", stderr); exit(2); }
    }
    printed_any_group = printed_any_group && 1;
    int fast = have_must && !o_invert && !o_after && !o_before && !o_only && !o_byte;
    static char *buf;
    static size_t cap;
    if (!buf) {
        cap = 1 << 17;
        buf = malloc(cap);
        if (!buf) { fputs("grep: out of memory\n", stderr); exit(2); }
    }
    size_t len = 0;
    int eof = 0, first = 1, done = 0;
    while (!done) {
        if (len == cap) {
            char *nb = realloc(buf, cap * 2);
            if (!nb) { fputs("grep: out of memory\n", stderr); exit(2); }
            buf = nb;
            cap *= 2;
        }
        ssize_t r = read(fd, buf + len, cap - len);
        if (r < 0) {
            if (errno == EINTR) continue;
            error_msg(name);
            break;
        }
        if (r == 0 || (regular && (size_t)r < cap - len)) eof = 1;
        len += (size_t)r;
        if (first && len) {
            first = 0;
            if (!o_text && cb_memchr(buf, 0, len) && eol != 0) f.binary = 1;
        }
        if (f.binary && r > 0) {                    /* GNU: in a binary file a NUL byte also ends a line */
            char *z = buf + len - r, *zend = buf + len;
            while ((z = cb_memchr(z, 0, (size_t)(zend - z)))) *z++ = '\n';
        }
        /* the complete lines in the buffer */
        char *lastnl = cb_memrchr(buf, eol, len);
        size_t whole = lastnl ? (size_t)(lastnl - buf) + 1 : 0;
        if (eof && whole < len) {
            /* the last line lacks a line end: treat it as complete */
            if (len == cap) {
                char *nb = realloc(buf, cap + 1);
                if (!nb) { fputs("grep: out of memory\n", stderr); exit(2); }
                buf = nb;
                cap++;
            }
            buf[len++] = eol;
            whole = len;
        }
        if (!whole && !eof) continue;
        if (fast) {
            if (fast_block(&f, buf, whole)) done = 1;
        } else {
            char *p = buf, *end = buf + whole;
            while (p < end) {
                char *e = cb_memchr(p, eol, (size_t)(end - p));
                if (handle_line(&f, p, (size_t)(e - p))) { done = 1; break; }
                f.offset += (unsigned long long)(e - p) + 1;
                p = e + 1;
            }
        }
        memmove(buf, buf + whole, len - whole);
        len -= whole;
        if (eof) break;
    }
    if (o_count) {
        if (o_names) {
            cb_outs(name);
            cb_outc(o_null ? 0 : ':');
        }
        cb_outnum((unsigned long long)f.selected);
        cb_outc('\n');
    }
    if ((o_list && f.selected) || (o_list_without && !f.selected)) {
        cb_outs(name);
        cb_outc(o_null ? 0 : '\n');
    }
    if (o_list_without && !f.selected && rc != 0) rc = 0;      /* -L: listing a file counts as success (GNU 3.5+) */
    for (long k = 0; k < o_before; k++) free(f.ring[k]);
    free(f.ring);
    free(f.ringlen);
}

static void grep_path(const char *path, const char *shown, int top);

struct dent { char *name; unsigned char type; };

static int cmp_dents(const void *a, const void *b) {
    return strcmp(((const struct dent *)a)->name, ((const struct dent *)b)->name);
}

/* One directory, in name order. The entry types from readdir spare a stat per entry: a regular file is opened
 * directly, a directory entered, a link skipped (-r) or followed (-R); only an unknown type is looked up. */
static void grep_dir(const char *path, const char *shown) {
    DIR *d = opendir(path);
    if (!d) { error_msg(path); return; }
    int n = 0, cap = 64;
    struct dent *v = malloc((size_t)cap * sizeof *v);
    struct dirent *e;
    while (v && (e = readdir(d))) {
        if (e->d_name[0] == '.' && (!e->d_name[1] || (e->d_name[1] == '.' && !e->d_name[2]))) continue;
        if (n == cap) {
            struct dent *nv = realloc(v, (size_t)(cap *= 2) * sizeof *v);
            if (!nv) break;
            v = nv;
        }
        v[n].name = strdup(e->d_name);
        v[n].type = e->d_type;
        if (v[n].name) n++;
    }
    closedir(d);
    if (!v) { fputs("grep: out of memory\n", stderr); exit(2); }
    qsort(v, (size_t)n, sizeof *v, cmp_dents);
    for (int i = 0; i < n; i++) {
        char *child = cb_join(path, v[i].name), *name = shown ? cb_join(shown, v[i].name) : NULL;
        const char *show = name ? name : v[i].name;
        if (v[i].type == DT_REG) {
            if (!skip_file(show, 0)) {
                int fd = open(child, O_RDONLY);
                if (fd < 0) error_msg(child);
                else { grep_fd_r(fd, show, 1); close(fd); }
            }
        } else if (v[i].type == DT_DIR) {
            if (!(nexclude_dirs && any_glob(exclude_dirs, nexclude_dirs, v[i].name))) grep_dir(child, show);
        } else if (v[i].type == DT_UNKNOWN || (v[i].type == DT_LNK && o_deref)) {
            grep_path(child, show, 0);
        }
        /* links under -r, FIFOs, sockets and devices met on the way are left alone */
        free(child);
        free(name);
        free(v[i].name);
    }
    free(v);
}

/* `shown` is the path printed: without the "./" of an implied "." */
static void grep_path(const char *path, const char *shown, int top) {
    struct stat st;
    int follow = top || o_deref;
    if ((follow ? stat(path, &st) : lstat(path, &st)) < 0) {
        if (!top && errno == ENOENT && lstat(path, &st) == 0) return;   /* a dangling link met on the way */
        error_msg(path);
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        if (!o_recursive) {
            errno = EISDIR;
            error_msg(path);
            return;
        }
        if (nexclude_dirs && (top ? suffix_glob(exclude_dirs, nexclude_dirs, path) : any_glob(exclude_dirs, nexclude_dirs, cb_base(path))))
            return;
        grep_dir(path, shown);
        return;
    }
    if (!top && !S_ISREG(st.st_mode)) return;          /* links (under -r), FIFOs and devices met on the way */
    if (skip_file(shown, top)) return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) { error_msg(path); return; }
    grep_fd(fd, shown);
    close(fd);
}

static char *patterns;
static size_t patlen;

static void add_pattern(const char *p, size_t n) {
    patterns = realloc(patterns, patlen + n + 2);
    if (!patterns) { fputs("grep: out of memory\n", stderr); exit(2); }
    if (patlen) patterns[patlen++] = '\n';
    memcpy(patterns + patlen, p, n);
    patlen += n;
    patterns[patlen] = 0;
}

static long number_arg(const char *s, const char *what) {
    char *e;
    long v = strtol(s, &e, 10);
    if (!*s || *e || v < 0) {
        fprintf(stderr, "grep: %s: invalid %s argument\n", s, what);
        exit(2);
    }
    return v;
}

int grep_main(int argc, char **argv) {
    int o, flags = 0, have_pattern = 0, names = -1, digits_ctx = -1, in_digits = 0;
    long after = -1, before = -1;
    cb_optind = 0;
    while ((o = cb_getopt(argc, argv, "EFGPiyvwxcLlqsrRHhnbozZaIUm:A:B:C:e:f:0123456789", longs)) != -1) {
        if (o >= '0' && o <= '9') {                     /* -NUM: context */
            digits_ctx = (in_digits ? digits_ctx * 10 : 0) + (o - '0');
            in_digits = cb_optpos != 0;                 /* more of the same number follows in this word */
            continue;
        }
        in_digits = 0;
        switch (o) {
        case 'E': flags = (flags & ~RE_LITERAL) | RE_EXT; break;
        case 'F': flags = (flags & ~RE_EXT) | RE_LITERAL; break;
        case 'G': flags &= ~(RE_EXT | RE_LITERAL); break;
        case 'P':
            fputs("grep: -P (Perl regular expressions) is not supported here; use -E\n", stderr);
            return 2;
        case 'i': case 'y': flags |= RE_ICASE; break;
        case O_NO_ICASE: flags &= ~RE_ICASE; break;
        case 'v': o_invert = 1; break;
        case 'w': flags |= RE_WORD; break;
        case 'x': flags |= RE_LINE; break;
        case 'c': o_count = 1; break;
        case 'l': o_list = 1; o_list_without = 0; break;
        case 'L': o_list_without = 1; o_list = 0; break;
        case 'q': o_quiet = 1; break;
        case 's': o_silent = 1; break;
        case 'r': o_recursive = 1; break;
        case 'R': o_recursive = 1; o_deref = 1; break;
        case 'H': names = 1; break;
        case 'h': names = 0; break;
        case 'n': o_number = 1; break;
        case 'b': o_byte = 1; break;
        case 'o': o_only = 1; break;
        case 'z': eol = 0; break;
        case 'Z': o_null = 1; break;
        case 'a': o_text = 1; break;
        case 'I': o_without_binary = 1; break;
        case 'U': case O_LINE_BUF: break;
        case 'm': o_max = number_arg(cb_optarg, "max count"); break;
        case 'A': after = number_arg(cb_optarg, "context length"); break;
        case 'B': before = number_arg(cb_optarg, "context length"); break;
        case 'C': after = before = number_arg(cb_optarg, "context length"); break;
        case 'e': add_pattern(cb_optarg, strlen(cb_optarg)); have_pattern = 1; break;
        case 'f': {
            size_t n;
            char *text = cb_read_all(cb_optarg, &n);
            if (!text) { fprintf(stderr, "grep: %s: %s\n", cb_optarg, strerror(errno)); return 2; }
            if (n && text[n - 1] == '\n') n--;
            if (n || cb_memchr(text, '\n', 1)) add_pattern(text, n);   /* each line a pattern; an empty file none */
            have_pattern = 1;
            free(text);
            break;
        }
        case O_INCLUDE: add_glob(&includes, &nincludes, cb_optarg); break;
        case O_EXCLUDE: add_glob(&excludes, &nexcludes, cb_optarg); break;
        case O_EXCLUDE_DIR: add_glob(&exclude_dirs, &nexclude_dirs, cb_optarg); break;
        case O_BINARY_FILES:
            if (!strcmp(cb_optarg, "without-match")) o_without_binary = 1;
            else if (!strcmp(cb_optarg, "text")) o_text = 1;
            else if (strcmp(cb_optarg, "binary")) { fputs("grep: unknown binary-files type\n", stderr); return 2; }
            break;
        case O_COLOR:
            if (cb_optarg && strcmp(cb_optarg, "never") && strcmp(cb_optarg, "auto") && strcmp(cb_optarg, "always") &&
                strcmp(cb_optarg, "none") && strcmp(cb_optarg, "tty") && strcmp(cb_optarg, "if-tty") &&
                strcmp(cb_optarg, "yes") && strcmp(cb_optarg, "no") && strcmp(cb_optarg, "force")) {
                fprintf(stderr, "grep: invalid argument '%s' for '--color'\n", cb_optarg);
                return 2;
            }
            break;
        case O_LABEL: label = cb_optarg; break;
        default:
            fputs(USAGE "Try 'grep --help' for more information.\n", stderr);
            return 2;
        }
    }
    if (digits_ctx >= 0) {
        if (after < 0) after = digits_ctx;
        if (before < 0) before = digits_ctx;
    }
    o_after = after > 0 ? after : 0;
    o_before = before > 0 ? before : 0;
    if (!have_pattern) {
        if (cb_optind >= argc) {
            fputs(USAGE "Try 'grep --help' for more information.\n", stderr);
            return 2;
        }
        add_pattern(argv[cb_optind], strlen(argv[cb_optind]));
        cb_optind++;
    }
    char err[128];
    if (!patterns) {
        /* only -f with empty files: no pattern, nothing matches (everything under -v) */
        re = cb_re_compile("a\\`", 3, 0, err, sizeof err);
    } else {
        re = cb_re_compile(patterns, patlen, flags | RE_NL_ALT | (eol == 0 ? 0 : RE_NL_NEG), err, sizeof err);
    }
    if (!re) {
        fprintf(stderr, "grep: %s\n", err);
        return 2;
    }
    size_t ml;
    const char *ms = cb_re_must(re, &ml, &must_whole);
    if (ms && ml) {
        cb_fixed_init(&must, ms, ml, (flags & RE_ICASE) != 0);
        have_must = 1;
    }
    if (o_quiet) o_count = o_list = o_list_without = 0;
    if (o_list || o_list_without) o_count = 0;
    int nfiles = argc - cb_optind;
    if (o_recursive && !nfiles) {                       /* the current directory, names without "./" */
        o_names = names != 0;
        grep_dir(".", NULL);
    } else if (!nfiles) {
        o_names = names == 1;
        grep_fd(0, label);
    } else {
        for (int i = cb_optind; i < argc; i++) {
            struct stat st;
            int dir = strcmp(argv[i], "-") && stat(argv[i], &st) == 0 && S_ISDIR(st.st_mode);
            o_names = names >= 0 ? names : nfiles > 1 || (dir && o_recursive);
            if (!strcmp(argv[i], "-")) {
                grep_fd(0, label);
                continue;
            }
            /* "dir/" shows its files as "dir/file" */
            char *shown = strdup(argv[i]);
            size_t sl = strlen(shown);
            while (dir && sl > 1 && shown[sl - 1] == '/') shown[--sl] = 0;
            grep_path(argv[i], shown, 1);
            free(shown);
        }
    }
    if (cb_out_failed()) return 2;
    if (had_error && !(o_quiet && rc == 0)) return 2;
    return rc;
}
