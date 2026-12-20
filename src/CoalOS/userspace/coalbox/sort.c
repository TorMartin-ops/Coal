/* Line tools with GNU coreutils' behaviour: sort, uniq, wc, tac.
 *
 *   sort [-bcdfgmnrsuVhz] [-k POS1[,POS2]]... [-t SEP] [-o FILE] [FILE...]
 *   uniq [-cdiuz] [-f N] [-s N] [-w N] [INPUT [OUTPUT]]
 *   wc [-clmwL] [FILE...]
 *   tac [FILE...]
 *
 * sort compares bytes (the C locale). Keys follow POSIX: fields are separated by -t's character, or else start at
 * the blank before a non-blank; -k2,2n.3b style positions and per-key b d f g h n r V. Lines that compare equal are
 * ordered by a last comparison of the whole line, unless -s or -u. -g compares as floating point (strtod-like,
 * decimal only); -h knows K M G T P E suffixes; -V compares digit runs numerically. The sort is a stable merge sort. */

#include "cb.h"
#include <libc/limits.h>

struct line { const char *s; size_t n; };

/* --- input --- */

static char **bufs;
static int nbufs;

/* Reads the files (or stdin) and splits them into lines at sep. Returns the number of lines; 0 lines is fine. */
static size_t read_lines(int nfiles, char **files, char sep, struct line **out, int *rc, const char *who) {
    size_t n = 0, cap = 0;
    struct line *v = NULL;
    static char *dash[] = { "-" };
    if (!nfiles) nfiles = 1, files = dash;
    for (int i = 0; i < nfiles; i++) {
        size_t len;
        char *b = cb_read_all(files[i], &len);
        if (!b) {
            cb_flush();
            fprintf(stderr, "%s: %s: %s\n", who, files[i], strerror(errno));
            *rc = 2;
            continue;
        }
        bufs = realloc(bufs, (size_t)(nbufs + 1) * sizeof *bufs);
        if (!bufs) { fputs("out of memory\n", stderr); exit(2); }
        bufs[nbufs++] = b;
        for (size_t p = 0; p < len;) {
            char *e = cb_memchr(b + p, sep, len - p);
            size_t l = e ? (size_t)(e - (b + p)) : len - p;
            if (n == cap) {
                cap = cap ? cap * 2 : 1024;
                v = realloc(v, cap * sizeof *v);
                if (!v) { fputs("out of memory\n", stderr); exit(2); }
            }
            v[n].s = b + p;
            v[n].n = l;
            n++;
            p += l + 1;
        }
    }
    *out = v;
    return n;
}

/* --- sort --- */

struct key {
    int f1, c1, f2, c2;         /* fields and characters, 1-based; f2 = 0: to the end of the line; c2 = 0: field end */
    int b1, b2;                 /* skip leading blanks at the start / end position */
    int num, gen, human, ver, rev, fold, dict;
};

static struct key keys[32], gkey;
static int nkeys, s_stable, s_unique, s_tab = -1;

static int blank(int c) { return c == ' ' || c == '\t'; }

/* The span of a key in a line. */
static void key_span(const struct key *k, const char *s, size_t n, const char **ks, const char **ke) {
    const char *end = s + n, *p = s;
    /* start: field f1 */
    for (int f = 1; f < k->f1 && p < end; f++) {
        if (s_tab >= 0) {
            const char *t = cb_memchr(p, s_tab, (size_t)(end - p));
            p = t ? t + 1 : end;
        } else {
            while (p < end && blank((unsigned char)*p)) p++;
            while (p < end && !blank((unsigned char)*p)) p++;
        }
    }
    if (k->b1) while (p < end && blank((unsigned char)*p)) p++;
    const char *start = p + (k->c1 > 1 ? k->c1 - 1 : 0);
    if (start > end) start = end;
    const char *q = end;
    if (k->f2) {
        q = s;
        for (int f = 1; f < k->f2 && q < end; f++) {
            if (s_tab >= 0) {
                const char *t = cb_memchr(q, s_tab, (size_t)(end - q));
                q = t ? t + 1 : end;
            } else {
                while (q < end && blank((unsigned char)*q)) q++;
                while (q < end && !blank((unsigned char)*q)) q++;
            }
        }
        if (k->c2) {
            if (k->b2) while (q < end && blank((unsigned char)*q)) q++;
            q += k->c2;
            if (q > end) q = end;
        } else {                                    /* to the end of field f2 */
            if (s_tab >= 0) {
                const char *t = cb_memchr(q, s_tab, (size_t)(end - q));
                q = t ? t : end;
            } else {
                while (q < end && blank((unsigned char)*q)) q++;
                while (q < end && !blank((unsigned char)*q)) q++;
            }
        }
    }
    if (q < start) q = start;
    *ks = start;
    *ke = q;
}

/* GNU -n: optional blanks, optional '-', digits, optional decimal part. Compared as strings of digits, any size. */
static int cmp_num(const char *a, const char *ae, const char *b, const char *be) {
    while (a < ae && blank((unsigned char)*a)) a++;
    while (b < be && blank((unsigned char)*b)) b++;
    int na = a < ae && *a == '-', nb = b < be && *b == '-';
    a += na, b += nb;
    const char *ai = a, *bi = b;
    while (ai < ae && isdigit((unsigned char)*ai)) ai++;
    while (bi < be && isdigit((unsigned char)*bi)) bi++;
    /* skip leading zeros */
    const char *a0 = a, *b0 = b;
    while (a0 < ai && *a0 == '0') a0++;
    while (b0 < bi && *b0 == '0') b0++;
    const char *af = ai, *bf = bi, *afe = ai, *bfe = bi;
    if (af < ae && *af == '.') { afe = af + 1; while (afe < ae && isdigit((unsigned char)*afe)) afe++; af++; } else af = afe = ai;
    if (bf < be && *bf == '.') { bfe = bf + 1; while (bfe < be && isdigit((unsigned char)*bfe)) bfe++; bf++; } else bf = bfe = bi;
    int zero_a = a0 == ai, zero_b = b0 == bi;
    for (const char *z = af; z < afe; z++) if (*z != '0') zero_a = 0;
    for (const char *z = bf; z < bfe; z++) if (*z != '0') zero_b = 0;
    if (zero_a) na = 0;                             /* -0 is 0 */
    if (zero_b) nb = 0;
    if (na != nb) return na ? -1 : 1;
    int r = 0;
    long la = ai - a0, lb = bi - b0;
    if (la != lb) r = la < lb ? -1 : 1;
    else {
        int c = memcmp(a0, b0, (size_t)la);
        if (c) r = c < 0 ? -1 : 1;
        else {
            for (; af < afe || bf < bfe; af++, bf++) {
                int x = af < afe ? *af : '0', y = bf < bfe ? *bf : '0';
                if (x != y) { r = x < y ? -1 : 1; break; }
            }
        }
    }
    return na ? -r : r;
}

static double to_double(const char *s, const char *e, int *ok) {
    while (s < e && blank((unsigned char)*s)) s++;
    int neg = 0;
    if (s < e && (*s == '-' || *s == '+')) neg = *s++ == '-';
    double v = 0, scale = 1;
    int digits = 0;
    while (s < e && isdigit((unsigned char)*s)) v = v * 10 + (*s++ - '0'), digits++;
    if (s < e && *s == '.') {
        s++;
        while (s < e && isdigit((unsigned char)*s)) scale /= 10, v += (*s++ - '0') * scale, digits++;
    }
    if (digits && s < e && (*s == 'e' || *s == 'E')) {
        const char *q = s + 1;
        int en = 0, ex = 0;
        if (q < e && (*q == '-' || *q == '+')) en = *q++ == '-';
        if (q < e && isdigit((unsigned char)*q)) {
            while (q < e && isdigit((unsigned char)*q)) ex = ex * 10 + (*q++ - '0');
            while (ex--) v = en ? v / 10 : v * 10;
        }
    }
    *ok = digits > 0;
    return neg ? -v : v;
}

static int cmp_human(const char *a, const char *ae, const char *b, const char *be) {
    static const char units[] = "KMGTPEZY";
    int oka, okb;
    double x = to_double(a, ae, &oka), y = to_double(b, be, &okb);
    const char *p;
    int ua = 0, ub = 0;
    for (p = a; p < ae && (isdigit((unsigned char)*p) || *p == '.' || *p == '-' || blank((unsigned char)*p)); p++) {}
    if (p < ae && strchr(units, *p) && *p) ua = (int)(strchr(units, *p) - units) + 1;
    for (p = b; p < be && (isdigit((unsigned char)*p) || *p == '.' || *p == '-' || blank((unsigned char)*p)); p++) {}
    if (p < be && strchr(units, *p) && *p) ub = (int)(strchr(units, *p) - units) + 1;
    int sa = x < 0 ? -1 : x > 0, sb = y < 0 ? -1 : y > 0;
    if (sa != sb) return sa < sb ? -1 : 1;
    if (ua != ub) return (ua < ub ? -1 : 1) * (sa ? sa : 1);
    return x < y ? -1 : x > y;
}

static int cmp_version(const char *a, const char *ae, const char *b, const char *be) {
    while (a < ae || b < be) {
        if (a < ae && b < be && isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
            while (a < ae && *a == '0') a++;
            while (b < be && *b == '0') b++;
            const char *x = a, *y = b;
            while (x < ae && isdigit((unsigned char)*x)) x++;
            while (y < be && isdigit((unsigned char)*y)) y++;
            if (x - a != y - b) return x - a < y - b ? -1 : 1;
            int c = memcmp(a, b, (size_t)(x - a));
            if (c) return c < 0 ? -1 : 1;
            a = x, b = y;
            continue;
        }
        int ca = a < ae ? (unsigned char)*a : -1, cb = b < be ? (unsigned char)*b : -1;
        /* letters before non-letters, as in Debian version ordering; ~ sorts first */
        if (ca != cb) {
            int wa = ca == '~' ? -2 : ca < 0 ? -1 : isalpha(ca) ? ca : ca + 256;
            int wb = cb == '~' ? -2 : cb < 0 ? -1 : isalpha(cb) ? cb : cb + 256;
            return wa < wb ? -1 : 1;
        }
        a++, b++;
    }
    return 0;
}

static int cmp_text(const struct key *k, const char *a, const char *ae, const char *b, const char *be) {
    if (!k->fold && !k->dict) {
        size_t la = (size_t)(ae - a), lb = (size_t)(be - b);
        int c = memcmp(a, b, la < lb ? la : lb);
        if (c) return c < 0 ? -1 : 1;
        return la < lb ? -1 : la > lb;
    }
    for (;;) {
        if (k->dict) {
            while (a < ae && !(isalnum((unsigned char)*a) || blank((unsigned char)*a))) a++;
            while (b < be && !(isalnum((unsigned char)*b) || blank((unsigned char)*b))) b++;
        }
        if (a >= ae || b >= be) return a < ae ? 1 : b < be ? -1 : 0;
        int x = (unsigned char)*a++, y = (unsigned char)*b++;
        if (k->fold) x = toupper(x), y = toupper(y);
        if (x != y) return x < y ? -1 : 1;
    }
}

static int cmp_key(const struct key *k, const struct line *x, const struct line *y) {
    const char *a, *ae, *b, *be;
    key_span(k, x->s, x->n, &a, &ae);
    key_span(k, y->s, y->n, &b, &be);
    int r;
    if (k->num) r = cmp_num(a, ae, b, be);
    else if (k->gen) {
        int oka, okb;
        double p = to_double(a, ae, &oka), q = to_double(b, be, &okb);
        r = oka != okb ? (oka ? 1 : -1) : p < q ? -1 : p > q;
    } else if (k->human) r = cmp_human(a, ae, b, be);
    else if (k->ver) r = cmp_version(a, ae, b, be);
    else r = cmp_text(k, a, ae, b, be);
    return k->rev ? -r : r;
}

static int cmp_lines(const struct line *x, const struct line *y) {
    int r = 0;
    if (nkeys) {
        for (int i = 0; i < nkeys && !r; i++) r = cmp_key(&keys[i], x, y);
    } else {
        struct key whole = gkey;
        whole.f1 = 1;
        r = cmp_key(&whole, x, y);
    }
    if (r || s_stable || s_unique) return r;
    size_t l = x->n < y->n ? x->n : y->n;       /* last resort: the whole line, bytewise */
    r = memcmp(x->s, y->s, l);
    r = r ? (r < 0 ? -1 : 1) : x->n < y->n ? -1 : x->n > y->n;
    return gkey.rev ? -r : r;
}

static void merge_sort(struct line *v, struct line *tmp, size_t n) {
    if (n < 2) return;
    if (n <= 16) {                                  /* insertion sort: stable */
        for (size_t i = 1; i < n; i++) {
            struct line t = v[i];
            size_t j = i;
            for (; j > 0 && cmp_lines(&v[j - 1], &t) > 0; j--) v[j] = v[j - 1];
            v[j] = t;
        }
        return;
    }
    size_t h = n / 2;
    merge_sort(v, tmp, h);
    merge_sort(v + h, tmp, n - h);
    if (cmp_lines(&v[h - 1], &v[h]) <= 0) return;
    memcpy(tmp, v, h * sizeof *v);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) v[k++] = cmp_lines(&v[j], &tmp[i]) < 0 ? v[j++] : tmp[i++];
    while (i < h) v[k++] = tmp[i++];
}

static int parse_mods(struct key *k, const char *s, int which) {
    for (; *s; s++) {
        switch (*s) {
        case 'b': if (which == 1) k->b1 = 1; else k->b2 = 1; break;
        case 'n': k->num = 1; break;
        case 'g': k->gen = 1; break;
        case 'h': k->human = 1; break;
        case 'V': k->ver = 1; break;
        case 'r': k->rev = 1; break;
        case 'f': k->fold = 1; break;
        case 'd': k->dict = 1; break;
        default: return -1;
        }
    }
    return 0;
}

static int parse_key(const char *spec) {
    if (nkeys == 32) return -1;
    struct key *k = &keys[nkeys];
    memset(k, 0, sizeof *k);
    char *e;
    k->f1 = (int)strtol(spec, &e, 10);
    if (e == spec || k->f1 < 1) return -1;
    if (*e == '.') {
        k->c1 = (int)strtol(e + 1, &e, 10);
        if (k->c1 < 1) return -1;
    }
    const char *comma = strchr(e, ',');
    char mods[16] = { 0 };
    size_t ml = comma ? (size_t)(comma - e) : strlen(e);
    if (ml >= sizeof mods) return -1;
    memcpy(mods, e, ml);
    if (parse_mods(k, mods, 1)) return -1;
    if (comma) {
        k->f2 = (int)strtol(comma + 1, &e, 10);
        if (e == comma + 1 || k->f2 < 1) return -1;
        if (*e == '.') k->c2 = (int)strtol(e + 1, &e, 10);
        if (parse_mods(k, e, 2)) return -1;
    }
    nkeys++;
    return 0;
}

static const struct cb_longopt sort_longs[] = {
    { "numeric-sort", 0, 'n' }, { "reverse", 0, 'r' }, { "unique", 0, 'u' }, { "key", 1, 'k' },
    { "field-separator", 1, 't' }, { "output", 1, 'o' }, { "stable", 0, 's' }, { "ignore-case", 0, 'f' },
    { "ignore-leading-blanks", 0, 'b' }, { "zero-terminated", 0, 'z' }, { "general-numeric-sort", 0, 'g' },
    { "human-numeric-sort", 0, 'h' }, { "version-sort", 0, 'V' }, { "check", 0, 'c' }, { "merge", 0, 'm' },
    { "dictionary-order", 0, 'd' }, { "parallel", 1, 'P' }, { "buffer-size", 1, 'S' }, { "temporary-directory", 1, 'T' },
    { NULL, 0, 0 },
};

int sort_main(int argc, char **argv) {
    int c, rc = 0, check = 0;
    char sep = '\n';
    const char *outfile = NULL;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "bcdfghk:mno:rsS:t:T:uVzCP:", sort_longs)) != -1) {
        switch (c) {
        case 'b': gkey.b1 = gkey.b2 = 1; break;
        case 'd': gkey.dict = 1; break;
        case 'f': gkey.fold = 1; break;
        case 'g': gkey.gen = 1; break;
        case 'h': gkey.human = 1; break;
        case 'n': gkey.num = 1; break;
        case 'r': gkey.rev = 1; break;
        case 'V': gkey.ver = 1; break;
        case 's': s_stable = 1; break;
        case 'u': s_unique = 1; break;
        case 'z': sep = 0; break;
        case 'c': case 'C': check = 1; break;
        case 'm': case 'S': case 'T': case 'P': break;
        case 'o': outfile = cb_optarg; break;
        case 't':
            if (strlen(cb_optarg) != 1 && strcmp(cb_optarg, "\\0")) {
                fprintf(stderr, "sort: multi-character tab '%s'\n", cb_optarg);
                return 2;
            }
            s_tab = strcmp(cb_optarg, "\\0") ? (unsigned char)cb_optarg[0] : 0;
            break;
        case 'k':
            if (parse_key(cb_optarg)) {
                fprintf(stderr, "sort: invalid key specification '%s'\n", cb_optarg);
                return 2;
            }
            break;
        default:
            fputs("Try 'sort --help' for more information.\n", stderr);
            return 2;
        }
    }
    /* global ordering options apply to keys that have none of their own */
    for (int i = 0; i < nkeys; i++) {
        struct key *k = &keys[i];
        if (!(k->b1 || k->b2 || k->num || k->gen || k->human || k->ver || k->rev || k->fold || k->dict)) {
            int f1 = k->f1, c1 = k->c1, f2 = k->f2, c2 = k->c2;
            *k = gkey;
            k->f1 = f1, k->c1 = c1, k->f2 = f2, k->c2 = c2;
        }
    }
    struct line *v;
    size_t n = read_lines(argc - cb_optind, argv + cb_optind, sep, &v, &rc, "sort");
    if (check) {
        for (size_t i = 1; i < n; i++) {
            int r = cmp_lines(&v[i - 1], &v[i]);
            if (r > 0 || (s_unique && r == 0)) {
                fprintf(stderr, "sort: %s:%lu: disorder: %.*s\n", cb_optind < argc ? argv[cb_optind] : "-",
                        (unsigned long)(i + 1), (int)v[i].n, v[i].s);
                return 1;
            }
        }
        return rc;
    }
    struct line *tmp = malloc((n / 2 + 1) * sizeof *tmp);
    if (!tmp) { fputs("sort: out of memory\n", stderr); return 2; }
    merge_sort(v, tmp, n);
    if (outfile) {                                  /* -o may name an input: everything is read already */
        int fd = open(outfile, O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) { fprintf(stderr, "sort: open failed: %s: %s\n", outfile, strerror(errno)); return 2; }
        cb_flush();
        dup2(fd, 1);
        close(fd);
    }
    for (size_t i = 0; i < n; i++) {
        if (s_unique && i && cmp_lines(&v[i - 1], &v[i]) == 0) continue;
        cb_out(v[i].s, v[i].n);
        cb_outc(sep);
    }
    if (cb_out_failed()) return 2;
    return rc;
}

/* --- uniq --- */

static int u_icase, u_skip_fields, u_skip_chars, u_width = -1;

static void u_key(const struct line *l, const char **s, size_t *n) {
    const char *p = l->s, *e = l->s + l->n;
    for (int f = 0; f < u_skip_fields; f++) {
        while (p < e && blank((unsigned char)*p)) p++;
        while (p < e && !blank((unsigned char)*p)) p++;
    }
    for (int k = 0; k < u_skip_chars && p < e; k++) p++;
    size_t len = (size_t)(e - p);
    if (u_width >= 0 && (size_t)u_width < len) len = (size_t)u_width;
    *s = p;
    *n = len;
}

static int u_same(const struct line *a, const struct line *b) {
    const char *x, *y;
    size_t nx, ny;
    u_key(a, &x, &nx);
    u_key(b, &y, &ny);
    if (nx != ny) return 0;
    if (!u_icase) return !memcmp(x, y, nx);
    for (size_t i = 0; i < nx; i++) if (tolower((unsigned char)x[i]) != tolower((unsigned char)y[i])) return 0;
    return 1;
}

int uniq_main(int argc, char **argv) {
    static const struct cb_longopt longs[] = {
        { "count", 0, 'c' }, { "repeated", 0, 'd' }, { "unique", 0, 'u' }, { "ignore-case", 0, 'i' },
        { "skip-fields", 1, 'f' }, { "skip-chars", 1, 's' }, { "check-chars", 1, 'w' }, { "zero-terminated", 0, 'z' },
        { NULL, 0, 0 },
    };
    int c, count = 0, rep = 0, uniq = 0, rc = 0;
    char sep = '\n';
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "cdDuif:s:w:z", longs)) != -1) {
        switch (c) {
        case 'c': count = 1; break;
        case 'd': case 'D': rep = 1; break;
        case 'u': uniq = 1; break;
        case 'i': u_icase = 1; break;
        case 'f': u_skip_fields = atoi(cb_optarg); break;
        case 's': u_skip_chars = atoi(cb_optarg); break;
        case 'w': u_width = atoi(cb_optarg); break;
        case 'z': sep = 0; break;
        default:
            fputs("Try 'uniq --help' for more information.\n", stderr);
            return 1;
        }
    }
    int nops = argc - cb_optind;
    if (nops > 2) { fprintf(stderr, "uniq: extra operand '%s'\n", argv[cb_optind + 2]); return 1; }
    if (nops == 2 && strcmp(argv[cb_optind + 1], "-")) {
        int fd = open(argv[cb_optind + 1], O_WRONLY | O_CREAT | O_TRUNC, 0666);
        if (fd < 0) return cb_err(NULL, argv[cb_optind + 1]);
        dup2(fd, 1);
        close(fd);
    }
    struct line *v;
    size_t n = read_lines(nops ? 1 : 0, argv + cb_optind, sep, &v, &rc, "uniq");
    for (size_t i = 0; i < n;) {
        size_t j = i + 1;
        while (j < n && u_same(&v[i], &v[j])) j++;
        size_t k = j - i;
        if ((!rep || k > 1) && (!uniq || k == 1)) {
            if (count) cb_printf("%7lu ", (unsigned long)k);
            cb_out(v[i].s, v[i].n);
            cb_outc(sep);
        }
        i = j;
    }
    if (cb_out_failed()) return 1;
    return rc ? 1 : 0;
}

/* --- tac --- */

int tac_main(int argc, char **argv) {
    int rc = 0;
    struct line *v;
    size_t n = read_lines(argc - 1, argv + 1, '\n', &v, &rc, "tac");
    for (size_t i = n; i-- > 0;) {
        cb_out(v[i].s, v[i].n);
        cb_outc('\n');
    }
    if (cb_out_failed()) return 1;
    return rc ? 1 : 0;
}

/* --- wc --- */

struct counts { unsigned long long l, w, c, m, L; int failed, regular; long long size; };

static void wc_count(int fd, struct counts *k) {
    static char buf[65536];
    int in_word = 0;
    unsigned long long col = 0;
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        k->c += (unsigned long long)r;
        for (ssize_t i = 0; i < r; i++) {
            unsigned char ch = (unsigned char)buf[i];
            if ((ch & 0xc0) != 0x80) k->m++;
            if (ch == '\n') {
                k->l++;
                if (col > k->L) k->L = col;
                col = 0;
            } else if (ch == '\t') col = (col + 8) & ~7ull;
            else if (isprint(ch)) col++;
            if (isspace(ch)) in_word = 0;
            else if (isprint(ch) || ch >= 0x80) {
                if (!in_word) k->w++;
                in_word = 1;
            }
        }
    }
    if (col > k->L) k->L = col;
}

static int wc_l, wc_w, wc_c, wc_m, wc_L;

static void wc_line(const struct counts *k, int width, const char *name) {
    int first = 1;
    unsigned long long vals[5] = { k->l, k->w, k->m, k->c, k->L };
    int on[5] = { wc_l, wc_w, wc_m, wc_c, wc_L };
    for (int i = 0; i < 5; i++) {
        if (!on[i]) continue;
        cb_printf(first ? "%*llu" : " %*llu", width, vals[i]);
        first = 0;
    }
    if (name) { cb_outc(' '); cb_outs(name); }
    cb_outc('\n');
}

int wc_main(int argc, char **argv) {
    static const struct cb_longopt longs[] = {
        { "lines", 0, 'l' }, { "words", 0, 'w' }, { "bytes", 0, 'c' }, { "chars", 0, 'm' },
        { "max-line-length", 0, 'L' }, { NULL, 0, 0 },
    };
    int o, rc = 0;
    cb_optind = 0;
    while ((o = cb_getopt(argc, argv, "lwcmL", longs)) != -1) {
        if (o == 'l') wc_l = 1;
        else if (o == 'w') wc_w = 1;
        else if (o == 'c') wc_c = 1;
        else if (o == 'm') wc_m = 1;
        else if (o == 'L') wc_L = 1;
        else { fputs("Try 'wc --help' for more information.\n", stderr); return 1; }
    }
    if (!wc_l && !wc_w && !wc_c && !wc_m && !wc_L) wc_l = wc_w = wc_c = 1;
    int nfiles = argc - cb_optind;
    char *dash[] = { NULL };
    char **files = nfiles ? argv + cb_optind : dash;
    int nf = nfiles ? nfiles : 1;
    struct counts *k = calloc((size_t)nf, sizeof *k), total;
    if (!k) return 1;
    memset(&total, 0, sizeof total);
    /* GNU's column width: digits of the total size of the regular files, at least 7 if any input is not one */
    int minw = 1;
    unsigned long long regular_total = 0;
    for (int i = 0; i < nf; i++) {
        const char *name = files[i];
        struct stat st;
        int r = !name || !strcmp(name, "-") ? fstat(0, &st) : stat(name, &st);
        if (r < 0) { k[i].failed = 1; continue; }
        if (S_ISREG(st.st_mode)) regular_total += (unsigned long long)st.st_size;
        else minw = 7;
    }
    int width = 1;
    for (unsigned long long t = regular_total; t >= 10; t /= 10) width++;
    if (width < minw) width = minw;
    if ((wc_l + wc_w + wc_c + wc_m + wc_L) == 1 && nf == 1) width = 1;
    if (k[0].failed && nf == 1) width = 1;
    for (int i = 0; i < nf; i++) {
        const char *name = files[i];
        int fd = !name || !strcmp(name, "-") ? 0 : open(name, O_RDONLY);
        if (fd < 0) {
            cb_flush();
            fprintf(stderr, "wc: %s: %s\n", name, strerror(errno));
            rc = 1;
            continue;
        }
        struct stat st;
        if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            cb_flush();
            fprintf(stderr, "wc: %s: Is a directory\n", name);
            rc = 1;
        } else {
            wc_count(fd, &k[i]);
        }
        if (fd > 0) close(fd);
        wc_line(&k[i], width, name);
        total.l += k[i].l, total.w += k[i].w, total.c += k[i].c, total.m += k[i].m;
        if (k[i].L > total.L) total.L = k[i].L;
    }
    if (nfiles > 1) wc_line(&total, width, "total");
    if (cb_out_failed()) return 1;
    return rc;
}
