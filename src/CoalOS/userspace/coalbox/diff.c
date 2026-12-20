/* diff: compare files line by line, GNU diff's normal and unified formats.
 *
 *   diff [-uqsrNiwbB] [-U N] [--label L]... FILE1 FILE2
 *
 * The common prefix and suffix are set aside and the rest is compared by longest common subsequence (at most
 * 25 million cells; larger differences are refused with status 2). Unified output has GNU's headers (path, tab,
 * mtime with nanoseconds, +0000), hunks with N lines of context merged when they touch, and "\ No newline at end
 * of file". -r walks directories ("Only in", "diff -r A B" lines); -N treats a missing file as empty. Where several
 * minimal diffs exist, the hunks may group lines differently from GNU's; they are always a correct edit script.
 * Exit status: 0 same, 1 different, 2 trouble. */

#include "cb.h"
#include <libc/time.h>

static int o_unified, o_context = 3, o_brief, o_same, o_recursive, o_newfile, o_icase, o_allspace, o_spacechange, o_blank;
static const char *labels[2];
static char switches[512];         /* the options as given, for -r's "diff -r A B" lines */
static int nlabels;

struct file {
    char *buf;
    size_t len;
    const char **line;
    size_t *llen;
    long n;
    int noeol;                  /* the last line has no newline */
    struct stat st;
};

static int load(const char *path, struct file *f) {
    memset(f, 0, sizeof f->st);
    f->buf = cb_read_all(path, &f->len);
    if (!f->buf) return -1;
    if (strcmp(path, "-")) stat(path, &f->st);
    else fstat(0, &f->st);
    long cap = 64;
    f->line = malloc((size_t)cap * sizeof *f->line);
    f->llen = malloc((size_t)cap * sizeof *f->llen);
    f->n = 0;
    for (size_t p = 0; p < f->len;) {
        char *e = cb_memchr(f->buf + p, '\n', f->len - p);
        size_t l = e ? (size_t)(e - (f->buf + p)) : f->len - p;
        if (f->n == cap) {
            cap *= 2;
            f->line = realloc(f->line, (size_t)cap * sizeof *f->line);
            f->llen = realloc(f->llen, (size_t)cap * sizeof *f->llen);
        }
        f->line[f->n] = f->buf + p;
        f->llen[f->n] = l;
        f->n++;
        if (!e) f->noeol = 1;
        p += l + 1;
    }
    return 0;
}

/* Lines compare equal under -i -w -b. */
static int same_line(const char *a, size_t la, const char *b, size_t lb) {
    if (!o_icase && !o_allspace && !o_spacechange) return la == lb && !memcmp(a, b, la);
    size_t i = 0, j = 0;
    for (;;) {
        if (o_allspace) {
            while (i < la && isspace((unsigned char)a[i])) i++;
            while (j < lb && isspace((unsigned char)b[j])) j++;
        } else if (o_spacechange) {
            int sa = i < la && isspace((unsigned char)a[i]), sb = j < lb && isspace((unsigned char)b[j]);
            if (sa || sb) {
                while (i < la && isspace((unsigned char)a[i])) i++;
                while (j < lb && isspace((unsigned char)b[j])) j++;
                if ((i < la) != (j < lb) || (sa != sb && i < la)) return 0;     /* trailing space is ignored */
                if (i >= la && j >= lb) return 1;
                if (sa != sb) return 0;
            }
        }
        if (i >= la || j >= lb) return i >= la && j >= lb;
        int x = (unsigned char)a[i++], y = (unsigned char)b[j++];
        if (o_icase) x = tolower(x), y = tolower(y);
        if (x != y) return 0;
    }
}

#define EQ(i, j) same_line(A->line[i], A->llen[i], B->line[j], B->llen[j])

/* Edit script: for each line of A, keep[i] = 1 if it is part of the common subsequence; same for B. */
static int compute(struct file *A, struct file *B, char *ka, char *kb) {
    long pre = 0, n = A->n, m = B->n;
    while (pre < n && pre < m && EQ(pre, pre)) ka[pre] = kb[pre] = 1, pre++;
    long suf = 0;
    while (suf < n - pre && suf < m - pre && EQ(n - 1 - suf, m - 1 - suf)) ka[n - 1 - suf] = kb[m - 1 - suf] = 1, suf++;
    long N = n - pre - suf, M = m - pre - suf;
    if (!N || !M) return 0;
    if ((double)(N + 1) * (double)(M + 1) > 25e6) return -1;
    unsigned int *L = calloc((size_t)(N + 1) * (size_t)(M + 1), sizeof *L);
    if (!L) return -1;
#define LL(i, j) L[(size_t)(i) * (size_t)(M + 1) + (size_t)(j)]
    for (long i = N - 1; i >= 0; i--)
        for (long j = M - 1; j >= 0; j--)
            LL(i, j) = EQ(pre + i, pre + j) ? LL(i + 1, j + 1) + 1 : LL(i + 1, j) >= LL(i, j + 1) ? LL(i + 1, j) : LL(i, j + 1);
    long i = 0, j = 0;
    while (i < N && j < M) {
        if (EQ(pre + i, pre + j) && LL(i, j) == LL(i + 1, j + 1) + 1) { ka[pre + i] = kb[pre + j] = 1; i++, j++; }
        else if (LL(i + 1, j) >= LL(i, j + 1)) i++;
        else j++;
    }
    free(L);
    return 0;
}

static void when(const struct stat *st, char *out, size_t cap) {
    struct tm tm;
    time_t t = st->st_mtime;
    gmtime_r(&t, &tm);
    char d[32];
    strftime(d, sizeof d, "%Y-%m-%d %H:%M:%S", &tm);
    snprintf(out, cap, "%s.%09ld +0000", d, st->st_mtime_nsec);
}

static void out_line(const char *tag, struct file *f, long i) {
    cb_outs(tag);
    cb_out(f->line[i], f->llen[i]);
    cb_outc('\n');
    if (i == f->n - 1 && f->noeol) cb_outs("\\ No newline at end of file\n");
}

static void range_normal(long from, long count) {         /* 1-based */
    if (count <= 1) cb_printf("%ld", count == 1 ? from : from - 1);
    else cb_printf("%ld,%ld", from, from + count - 1);
}

static void range_unified(long start, long count) {        /* start: 0-based index of the first line */
    if (count == 1) cb_printf("%ld", start + 1);
    else if (count == 0) cb_printf("%ld,0", start);
    else cb_printf("%ld,%ld", start + 1, count);
}

/* Changes as (i0, i1, j0, j1): lines A[i0,i1) replaced by B[j0,j1). */
struct change { long i0, i1, j0, j1; };

static int changes(struct file *A, struct file *B, const char *ka, const char *kb, struct change **out) {
    int n = 0, cap = 16;
    struct change *v = malloc((size_t)cap * sizeof *v);
    long i = 0, j = 0;
    while (i < A->n || j < B->n) {
        if (i < A->n && j < B->n && ka[i] && kb[j]) { i++, j++; continue; }
        long i0 = i, j0 = j;
        while (i < A->n && !ka[i]) i++;
        while (j < B->n && !kb[j]) j++;
        if (n == cap) v = realloc(v, (size_t)(cap *= 2) * sizeof *v);
        v[n++] = (struct change){ i0, i, j0, j };
    }
    *out = v;
    return n;
}

static int is_blank_change(struct file *A, struct file *B, const struct change *c) {
    for (long i = c->i0; i < c->i1; i++) if (A->llen[i]) return 0;
    for (long j = c->j0; j < c->j1; j++) if (B->llen[j]) return 0;
    return 1;
}

static int diff_files(const char *p1, const char *p2, const char *show1, const char *show2, const char *rheader) {
    struct file A, B;
    int miss1 = 0, miss2 = 0;
    if (load(p1, &A) < 0) {
        if (o_newfile && errno == ENOENT) { memset(&A, 0, sizeof A); miss1 = 1; }
        else { cb_flush(); fprintf(stderr, "diff: %s: %s\n", p1, strerror(errno)); return 2; }
    }
    if (load(p2, &B) < 0) {
        if (o_newfile && errno == ENOENT) { memset(&B, 0, sizeof B); miss2 = 1; }
        else { cb_flush(); fprintf(stderr, "diff: %s: %s\n", p2, strerror(errno)); return 2; }
    }
    int same_bytes = A.len == B.len && (!A.len || !memcmp(A.buf, B.buf, A.len));
    if (same_bytes) {
        if (o_same) cb_printf("Files %s and %s are identical\n", show1, show2);
        return 0;
    }
    char *ka = calloc((size_t)A.n + 1, 1), *kb = calloc((size_t)B.n + 1, 1);
    if (compute(&A, &B, ka, kb) < 0) { cb_flush(); fprintf(stderr, "diff: files are too different to compare here\n"); return 2; }
    /* a missing final newline makes the last lines differ, even when their text is equal */
    if (A.n && B.n && A.noeol != B.noeol && ka[A.n - 1] && kb[B.n - 1]) ka[A.n - 1] = kb[B.n - 1] = 0;
    struct change *ch;
    int nch = changes(&A, &B, ka, kb, &ch);
    if (o_blank) {
        int k = 0;
        for (int c = 0; c < nch; c++) if (!is_blank_change(&A, &B, &ch[c])) ch[k++] = ch[c];
        nch = k;
    }
    if (!nch) {
        if (o_same) cb_printf("Files %s and %s are identical\n", show1, show2);
        return 0;
    }
    if (o_brief) { cb_printf("Files %s and %s differ\n", show1, show2); return 1; }
    if (rheader) cb_printf("%s\n", rheader);
    if (!o_unified) {
        for (int c = 0; c < nch; c++) {
            struct change *x = &ch[c];
            long da = x->i1 - x->i0, db = x->j1 - x->j0;
            range_normal(x->i0 + 1, da);
            cb_outc(da && db ? 'c' : da ? 'd' : 'a');
            range_normal(x->j0 + 1, db);
            cb_outc('\n');
            for (long i = x->i0; i < x->i1; i++) out_line("< ", &A, i);
            if (da && db) cb_outs("---\n");
            for (long j = x->j0; j < x->j1; j++) out_line("> ", &B, j);
        }
        return 1;
    }
    char t1[64], t2[64];
    when(&A.st, t1, sizeof t1);
    when(&B.st, t2, sizeof t2);
    if (miss1) strcpy(t1, "1970-01-01 00:00:00.000000000 +0000");
    if (miss2) strcpy(t2, "1970-01-01 00:00:00.000000000 +0000");
    if (nlabels > 0) cb_printf("--- %s\n", labels[0]); else cb_printf("--- %s\t%s\n", show1, t1);
    if (nlabels > 1) cb_printf("+++ %s\n", labels[1]); else cb_printf("+++ %s\t%s\n", show2, t2);
    for (int c = 0; c < nch;) {
        int e = c;
        while (e + 1 < nch && ch[e + 1].i0 - ch[e].i1 <= 2 * o_context) e++;
        long a0 = ch[c].i0 - o_context, b0 = ch[c].j0 - o_context;
        if (a0 < 0) a0 = 0;
        if (b0 < 0) b0 = 0;
        long a1 = ch[e].i1 + o_context, b1 = ch[e].j1 + o_context;
        if (a1 > A.n) a1 = A.n;
        if (b1 > B.n) b1 = B.n;
        /* the context before is the same number of lines on both sides */
        long pre = ch[c].i0 - a0 < ch[c].j0 - b0 ? ch[c].i0 - a0 : ch[c].j0 - b0;
        a0 = ch[c].i0 - pre, b0 = ch[c].j0 - pre;
        long post = a1 - ch[e].i1 < b1 - ch[e].j1 ? a1 - ch[e].i1 : b1 - ch[e].j1;
        a1 = ch[e].i1 + post, b1 = ch[e].j1 + post;
        cb_outs("@@ -");
        range_unified(a0, a1 - a0);
        cb_outs(" +");
        range_unified(b0, b1 - b0);
        cb_outs(" @@\n");
        long i = a0, j = b0;
        for (int k = c; k <= e; k++) {
            for (; i < ch[k].i0; i++, j++) out_line(" ", &A, i);
            for (; i < ch[k].i1; i++) out_line("-", &A, i);
            for (; j < ch[k].j1; j++) out_line("+", &B, j);
        }
        for (; i < a1; i++, j++) out_line(" ", &A, i);
        c = e + 1;
    }
    return 1;
}

static int cmp_names(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

static int diff_dirs(const char *d1, const char *d2) {
    int n1, n2, rc = 0;
    char **v1 = cb_list_dir(d1, &n1), **v2 = cb_list_dir(d2, &n2);
    if (!v1 || !v2) { cb_flush(); fprintf(stderr, "diff: %s: %s\n", v1 ? d2 : d1, strerror(errno)); return 2; }
    qsort(v1, (size_t)n1, sizeof *v1, cmp_names);
    qsort(v2, (size_t)n2, sizeof *v2, cmp_names);
    int i = 0, j = 0;
    while (i < n1 || j < n2) {
        int c = i >= n1 ? 1 : j >= n2 ? -1 : strcmp(v1[i], v2[j]);
        if (c && !o_newfile) {
            cb_printf("Only in %s: %s\n", c < 0 ? d1 : d2, c < 0 ? v1[i] : v2[j]);
            if (rc < 1) rc = 1;
            if (c < 0) i++; else j++;
            continue;
        }
        const char *name = c <= 0 ? v1[i] : v2[j];
        char *p1 = cb_join(d1, name), *p2 = cb_join(d2, name);
        struct stat s1, s2;
        int e1 = stat(p1, &s1), e2 = stat(p2, &s2);
        int r;
        if (!e1 && !e2 && S_ISDIR(s1.st_mode) && S_ISDIR(s2.st_mode)) {
            if (o_recursive) r = diff_dirs(p1, p2);
            else { cb_printf("Common subdirectories: %s and %s\n", p1, p2); r = 0; }
        }
        else if ((!e1 && S_ISDIR(s1.st_mode)) != (!e2 && S_ISDIR(s2.st_mode)) && !e1 && !e2) {
            cb_printf("File %s is a %s while file %s is a %s\n", p1, S_ISDIR(s1.st_mode) ? "directory" : "regular file",
                      p2, S_ISDIR(s2.st_mode) ? "directory" : "regular file");
            r = 1;
        } else {
            char hdr[8192];
            snprintf(hdr, sizeof hdr, "diff%s %s %s", switches, p1, p2);
            r = diff_files(p1, p2, p1, p2, o_brief ? NULL : hdr);
        }
        if (r > rc) rc = r;
        free(p1);
        free(p2);
        if (c <= 0) i++;
        if (c >= 0) j++;
    }
    cb_free_names(v1, n1);
    cb_free_names(v2, n2);
    return rc;
}

int diff_main(int argc, char **argv) {
    static const struct cb_longopt longs[] = {
        { "unified", 2, 'u' }, { "brief", 0, 'q' }, { "report-identical-files", 0, 's' }, { "recursive", 0, 'r' },
        { "new-file", 0, 'N' }, { "ignore-case", 0, 'i' }, { "ignore-all-space", 0, 'w' },
        { "ignore-space-change", 0, 'b' }, { "ignore-blank-lines", 0, 'B' }, { "label", 1, 'L' }, { "text", 0, 'a' },
        { "color", 2, 'C' }, { NULL, 0, 0 },
    };
    int c;
    for (int i = 1; i < argc && strlen(switches) + strlen(argv[i]) + 2 < sizeof switches; i++) {
        if (!strcmp(argv[i], "--")) break;
        if (argv[i][0] == '-' && argv[i][1]) { strcat(switches, " "); strcat(switches, argv[i]); }
    }
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "uU:qsrNiwbBaL:", longs)) != -1) {
        switch (c) {
        case 'u': o_unified = 1; if (cb_optarg) o_context = atoi(cb_optarg); break;
        case 'U': o_unified = 1; o_context = atoi(cb_optarg); break;
        case 'q': o_brief = 1; break;
        case 's': o_same = 1; break;
        case 'r': o_recursive = 1; break;
        case 'N': o_newfile = 1; break;
        case 'i': o_icase = 1; break;
        case 'w': o_allspace = 1; break;
        case 'b': o_spacechange = 1; break;
        case 'B': o_blank = 1; break;
        case 'L': if (nlabels < 2) labels[nlabels++] = cb_optarg; break;
        case 'a': case 'C': break;
        default:
            fputs("diff: Try 'diff --help' for more information.\n", stderr);
            return 2;
        }
    }
    if (argc - cb_optind != 2) {
        if (argc - cb_optind < 2) fprintf(stderr, "diff: missing operand after '%s'\n", argv[argc - 1]);
        else fprintf(stderr, "diff: extra operand '%s'\n", argv[cb_optind + 2]);
        fputs("diff: Try 'diff --help' for more information.\n", stderr);
        return 2;
    }
    const char *a = argv[cb_optind], *b = argv[cb_optind + 1];
    struct stat sa, sb;
    int da = strcmp(a, "-") && stat(a, &sa) == 0 && S_ISDIR(sa.st_mode), db = strcmp(b, "-") && stat(b, &sb) == 0 && S_ISDIR(sb.st_mode);
    int rc;
    if (da && db) {
        rc = diff_dirs(a, b);
    } else if (da || db) {                          /* diff DIR FILE: DIR/basename(FILE) */
        const char *dir = da ? a : b, *file = da ? b : a;
        char *p = cb_join(dir, cb_base(file));
        rc = da ? diff_files(p, file, p, file, NULL) : diff_files(file, p, file, p, NULL);
        free(p);
    } else rc = diff_files(a, b, a, b, NULL);
    if (cb_out_failed()) return 2;
    return rc;
}
