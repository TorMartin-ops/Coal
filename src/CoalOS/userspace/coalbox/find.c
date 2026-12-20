/* find: GNU find's expressions for what agents run.
 *
 *   find [-H|-L|-P] [PATH...] [EXPRESSION]
 *
 * Operators: ( ) ! -not -a -and -o -or , (precedence ! > -a > -o > ,).
 * Options: -maxdepth N -mindepth N -depth -d -xdev -mount -noleaf -regextype TYPE -ignore_readdir_race.
 * Tests: -name -iname -path -ipath -wholename -iwholename -regex -iregex -type (with comma lists) -size [+-]N[cwbkMG]
 *        -mtime -mmin -atime -amin -ctime -cmin [+-]N, -newer FILE, -empty, -executable -readable -writable,
 *        -perm MODE|-MODE|/MODE (octal), -true -false -links N.
 * Actions: -print -print0 -printf FORMAT (%p %f %h %P %s %d %y %m %k %T@ %A@ %C@ %% and \n \t \0 \\), -exec CMD ;
 *        -exec CMD {} +, -execdir CMD ; and +, -delete, -prune, -quit.
 * Without an action the whole expression is followed by -print. Directories are read in their own order (as GNU).
 * -regex defaults to GNU's emacs syntax, approximated here as basic syntax where + and ? repeat.
 * Not supported (status 1 with a message): -ok, -okdir, -ls, -fls, -fprint*, -user, -group, -samefile, ...
 * Exit status: 1 if a path could not be read or an -exec ... + command failed, else 0. */

#include "cb.h"
#include "regex.h"
#include <libc/time.h>
#include <libc/limits.h>

enum { N_AND, N_OR, N_NOT, N_COMMA, N_TRUE, N_FALSE, N_NAME, N_PATH, N_REGEX, N_TYPE, N_SIZE, N_TIME, N_NEWER,
       N_EMPTY, N_ACCESS, N_PERM, N_LINKS, N_PRINT, N_PRINT0, N_PRINTF, N_EXEC, N_DELETE, N_PRUNE, N_QUIT };

struct node {
    int type;
    struct node *l, *r;
    const char *s;              /* pattern, printf format */
    int icase, cmp;             /* cmp: -1 less, 0 exactly, 1 more */
    long long n;                /* size units, time count, links */
    long long unit;
    int which;                  /* time: 'm' 'a' 'c'; access: R_OK...; perm: 0 exact, '-' all, '/' any */
    long sec, nsec;             /* -newer */
    unsigned types;             /* -type: bit per letter */
    struct cb_re *re;
    /* exec */
    char **argv;
    int argc, plus, dir;
    char **batch;               /* {} +: collected paths */
    int nbatch, capbatch;
    size_t batch_bytes;
    const char *batch_dir;
};

static char **av;
static int ac, ai;
static int o_maxdepth = INT_MAX, o_mindepth, o_depth, o_follow, o_follow_cmd, have_action, regex_ext, quitting;
static int rc;
static time_t now;
static struct node **execs;
static int nexecs;

static void fail(const char *fmt, const char *a) {
    cb_flush();
    fprintf(stderr, "find: ");
    fprintf(stderr, fmt, a);
    fputc('\n', stderr);
    exit(1);
}

static struct node *mk(int type) {
    struct node *n = calloc(1, sizeof *n);
    if (!n) fail("%s", "out of memory");
    n->type = type;
    return n;
}

static const char *arg(const char *opt) {
    if (ai >= ac) fail("missing argument to `%s'", opt);
    return av[ai++];
}

static long long number(const char *s, const char *opt, int *cmp, char *unit) {
    *cmp = 0;
    if (*s == '+') *cmp = 1, s++;
    else if (*s == '-') *cmp = -1, s++;
    char *e;
    long long v = strtoll(s, &e, 10);
    if (e == s) fail("invalid argument `%s' to `-size'", opt);
    if (unit) *unit = *e, e += *e != 0;
    if (*e) {
        cb_flush();
        fprintf(stderr, "find: invalid argument `%s' to `%s'\n", s, opt);
        exit(1);
    }
    return v;
}

static struct node *parse_or(void);

static struct node *parse_primary(void) {
    if (ai >= ac) fail("%s", "expected an expression");
    const char *a = av[ai++];
    struct node *n;
    if (!strcmp(a, "(")) {
        n = parse_or();
        if (ai >= ac || strcmp(av[ai], ")")) fail("%s", "invalid expression; you have too many '('");
        ai++;
        return n;
    }
    if (!strcmp(a, "!") || !strcmp(a, "-not")) {
        n = mk(N_NOT);
        n->l = parse_primary();
        return n;
    }
    /* options: evaluate as true */
    if (!strcmp(a, "-maxdepth") || !strcmp(a, "-mindepth")) {
        const char *v = arg(a);
        char *e;
        long d = strtol(v, &e, 10);
        if (!*v || *e || d < 0) fail("invalid argument to -maxdepth: %s", v);
        if (a[2] == 'a') o_maxdepth = (int)d;
        else o_mindepth = (int)d;
        return mk(N_TRUE);
    }
    if (!strcmp(a, "-depth") || !strcmp(a, "-d")) { o_depth = 1; return mk(N_TRUE); }
    if (!strcmp(a, "-xdev") || !strcmp(a, "-mount") || !strcmp(a, "-noleaf") || !strcmp(a, "-ignore_readdir_race") ||
        !strcmp(a, "-follow")) {
        if (!strcmp(a, "-follow")) o_follow = 1;
        return mk(N_TRUE);
    }
    if (!strcmp(a, "-regextype")) {
        const char *t = arg(a);
        if (!strcmp(t, "posix-extended") || !strcmp(t, "egrep") || !strcmp(t, "posix-egrep")) regex_ext = 1;
        else if (!strcmp(t, "posix-basic") || !strcmp(t, "grep") || !strcmp(t, "sed")) regex_ext = 2;
        else if (!strcmp(t, "emacs") || !strcmp(t, "findutils-default")) regex_ext = 0;
        else fail("Unknown regular expression type `%s'", t);
        return mk(N_TRUE);
    }
    if (!strcmp(a, "-true")) return mk(N_TRUE);
    if (!strcmp(a, "-false")) return mk(N_FALSE);
    if (!strcmp(a, "-name") || !strcmp(a, "-iname") || !strcmp(a, "-path") || !strcmp(a, "-ipath") ||
        !strcmp(a, "-wholename") || !strcmp(a, "-iwholename")) {
        n = mk(a[1] == 'n' || a[2] == 'n' ? N_NAME : N_PATH);
        n->icase = a[1] == 'i';
        n->s = arg(a);
        return n;
    }
    if (!strcmp(a, "-regex") || !strcmp(a, "-iregex")) {
        n = mk(N_REGEX);
        const char *p = arg(a);
        char err[128], *pat = malloc(2 * strlen(p) + 1);
        if (!pat) fail("%s", "out of memory");
        if (regex_ext == 0) {                       /* emacs: + and ? repeat, \| groups like BRE */
            size_t k = 0;
            for (const char *q = p; *q; q++) {
                if (*q == '\\' && q[1]) { pat[k++] = *q++; pat[k++] = *q; continue; }
                if (*q == '+' || *q == '?') pat[k++] = '\\';
                pat[k++] = *q;
            }
            pat[k] = 0;
        } else strcpy(pat, p);
        n->re = cb_re_compile(pat, strlen(pat), RE_LINE | (regex_ext == 1 ? RE_EXT : 0) | (a[1] == 'i' ? RE_ICASE : 0), err, sizeof err);
        if (!n->re) fail("invalid regular expression: %s", err);
        free(pat);
        return n;
    }
    if (!strcmp(a, "-type") || !strcmp(a, "-xtype")) {
        n = mk(N_TYPE);
        const char *t = arg(a);
        for (const char *p = t; *p; p++) {
            const char *k = strchr("fdlpsbc", *p);
            if (!k || !*p) fail("Unknown argument to -type: %s", t);
            n->types |= 1u << (k - "fdlpsbc");
            if (p[1] == ',') p++;
            else if (p[1]) fail("Must separate multiple arguments to -type using: ','%s", "");
        }
        return n;
    }
    if (!strcmp(a, "-size")) {
        n = mk(N_SIZE);
        char unit;
        n->n = number(arg(a), a, &n->cmp, &unit);
        switch (unit) {
        case 0: case 'b': n->unit = 512; break;
        case 'c': n->unit = 1; break;
        case 'w': n->unit = 2; break;
        case 'k': n->unit = 1024; break;
        case 'M': n->unit = 1048576; break;
        case 'G': n->unit = 1073741824; break;
        default: fail("invalid -size type `%s'", a);
        }
        return n;
    }
    if (!strcmp(a, "-mtime") || !strcmp(a, "-atime") || !strcmp(a, "-ctime") ||
        !strcmp(a, "-mmin") || !strcmp(a, "-amin") || !strcmp(a, "-cmin")) {
        n = mk(N_TIME);
        n->which = a[1];
        n->unit = a[2] == 'm' && a[3] == 'i' ? 60 : 86400;
        n->n = number(arg(a), a, &n->cmp, NULL);
        return n;
    }
    if (!strcmp(a, "-newer") || !strcmp(a, "-anewer") || !strcmp(a, "-cnewer")) {
        n = mk(N_NEWER);
        const char *f = arg(a);
        struct stat st;
        if ((o_follow ? stat(f, &st) : lstat(f, &st)) < 0) {
            cb_flush();
            fprintf(stderr, "find: '%s': %s\n", f, strerror(errno));
            exit(1);
        }
        n->which = a[1] == 'n' ? 'm' : a[1];
        n->sec = st.st_mtime;
        n->nsec = st.st_mtime_nsec;
        return n;
    }
    if (!strcmp(a, "-empty")) return mk(N_EMPTY);
    if (!strcmp(a, "-executable") || !strcmp(a, "-readable") || !strcmp(a, "-writable")) {
        n = mk(N_ACCESS);
        n->which = a[1] == 'e' ? X_OK : a[1] == 'r' ? R_OK : W_OK;
        return n;
    }
    if (!strcmp(a, "-perm")) {
        n = mk(N_PERM);
        const char *m = arg(a);
        if (*m == '-' || *m == '/') n->which = *m++;
        char *e;
        n->n = strtol(m, &e, 8);
        if (!*m || *e) fail("invalid mode `%s' (only octal modes are supported here)", m);
        return n;
    }
    if (!strcmp(a, "-links")) {
        n = mk(N_LINKS);
        n->n = number(arg(a), a, &n->cmp, NULL);
        return n;
    }
    if (!strcmp(a, "-print")) { have_action = 1; return mk(N_PRINT); }
    if (!strcmp(a, "-print0")) { have_action = 1; return mk(N_PRINT0); }
    if (!strcmp(a, "-printf")) { have_action = 1; n = mk(N_PRINTF); n->s = arg(a); return n; }
    if (!strcmp(a, "-delete")) { have_action = 1; o_depth = 1; return mk(N_DELETE); }
    if (!strcmp(a, "-prune")) return mk(N_PRUNE);
    if (!strcmp(a, "-quit")) return mk(N_QUIT);
    if (!strcmp(a, "-exec") || !strcmp(a, "-execdir")) {
        have_action = 1;
        n = mk(N_EXEC);
        n->dir = a[5] == 'd';
        n->argv = av + ai;
        int k = ai;
        for (; k < ac; k++) {
            if (!strcmp(av[k], ";")) break;
            if (!strcmp(av[k], "+") && k > ai && !strcmp(av[k - 1], "{}")) { n->plus = 1; break; }
        }
        if (k >= ac || k == ai) fail("missing argument to `%s'", a);
        n->argc = k - ai - (n->plus ? 1 : 0);       /* {} + : the {} is where the batch goes */
        av[k] = NULL;
        ai = k + 1;
        if (n->plus) {
            execs = realloc(execs, (size_t)(nexecs + 1) * sizeof *execs);
            if (!execs) fail("%s", "out of memory");
            execs[nexecs++] = n;
        }
        return n;
    }
    if (!strcmp(a, "-ok") || !strcmp(a, "-okdir") || !strcmp(a, "-ls") || !strcmp(a, "-fls") || !strncmp(a, "-fprint", 7))
        fail("%s is not supported here", a);
    if (a[0] == '-') fail("unknown predicate `%s'", a);
    fail("paths must precede expression: `%s'", a);
    return NULL;
}

static int at_operator_end(void) {
    return ai >= ac || !strcmp(av[ai], ")") || !strcmp(av[ai], "-o") || !strcmp(av[ai], "-or") || !strcmp(av[ai], ",");
}

static struct node *parse_and(void) {
    struct node *l = parse_primary();
    while (!at_operator_end()) {
        if (!strcmp(av[ai], "-a") || !strcmp(av[ai], "-and")) ai++;
        struct node *n = mk(N_AND);
        n->l = l;
        n->r = parse_primary();
        l = n;
    }
    return l;
}

static struct node *parse_orx(void) {
    struct node *l = parse_and();
    while (ai < ac && (!strcmp(av[ai], "-o") || !strcmp(av[ai], "-or"))) {
        ai++;
        struct node *n = mk(N_OR);
        n->l = l;
        n->r = parse_and();
        l = n;
    }
    return l;
}

static struct node *parse_or(void) {
    struct node *l = parse_orx();
    while (ai < ac && !strcmp(av[ai], ",")) {
        ai++;
        struct node *n = mk(N_COMMA);
        n->l = l;
        n->r = parse_orx();
        l = n;
    }
    return l;
}

/* --- evaluation --- */

struct visit {
    const char *path;           /* as printed */
    const char *start;          /* the starting point it was found under */
    struct stat st;
    int depth, prune;
};

static int glob_icase(const char *pat, const char *s) {
    char *p = strdup(pat), *t = strdup(s);
    if (!p || !t) fail("%s", "out of memory");
    for (char *q = p; *q; q++) *q = (char)tolower((unsigned char)*q);
    for (char *q = t; *q; q++) *q = (char)tolower((unsigned char)*q);
    int r = pattern_match(p, t);
    free(p);
    free(t);
    return r;
}

/* The name -name and %f use: the last component, trailing slashes ignored ("d/" is "d", "/" is "/"). */
static const char *base_name(const char *path, char *buf, size_t cap) {
    size_t n = strlen(path);
    while (n > 1 && path[n - 1] == '/') n--;
    size_t s = n;
    while (s > 0 && path[s - 1] != '/') s--;
    if (n - s >= cap) n = s + cap - 1;
    if (n == s && n) s = n - 1;                 /* "/" */
    memcpy(buf, path + s, n - s);
    buf[n - s] = 0;
    return buf;
}

static int cmpval(long long v, long long n, int cmp) {
    return cmp > 0 ? v > n : cmp < 0 ? v < n : v == n;
}

static void print_escaped(const char *f, struct visit *v);
static void exec_flush(struct node *n);

static int is_type(const struct stat *st, unsigned types) {
    unsigned m = st->st_mode, bit = S_ISREG(m) ? 1 : S_ISDIR(m) ? 2 : S_ISLNK(m) ? 4 : S_ISFIFO(m) ? 8 :
                                   S_ISSOCK(m) ? 16 : S_ISBLK(m) ? 32 : S_ISCHR(m) ? 64 : 0;
    return (types & bit) != 0;
}

static char *dir_of(const char *path) {
    char *d = strdup(path);
    if (!d) fail("%s", "out of memory");
    char *s = strrchr(d, '/');
    if (!s) strcpy(d, ".");
    else if (s == d) d[1] = 0;
    else *s = 0;
    return d;
}

static int eval(struct node *n, struct visit *v) {
    char buf[PATH_MAX];
    switch (n->type) {
    case N_AND: return eval(n->l, v) && !quitting && eval(n->r, v);
    case N_OR: return eval(n->l, v) || (!quitting && eval(n->r, v));
    case N_COMMA: eval(n->l, v); return !quitting && eval(n->r, v);
    case N_NOT: return !eval(n->l, v);
    case N_TRUE: return 1;
    case N_FALSE: return 0;
    case N_NAME: {
        const char *b = base_name(v->path, buf, sizeof buf);
        return n->icase ? glob_icase(n->s, b) : pattern_match(n->s, b);
    }
    case N_PATH: return n->icase ? glob_icase(n->s, v->path) : pattern_match(n->s, v->path);
    case N_REGEX: return cb_re_exec(n->re, v->path, strlen(v->path), 0, 0, NULL, 0) == 1;
    case N_TYPE: return is_type(&v->st, n->types);
    case N_SIZE: {
        long long units = (v->st.st_size + n->unit - 1) / n->unit;
        return cmpval(units, n->n, n->cmp);
    }
    case N_TIME: {
        long t = n->which == 'm' ? v->st.st_mtime : n->which == 'a' ? v->st.st_atime : v->st.st_ctime;
        long long age = (long long)(now - t);
        if (n->unit == 60 && n->cmp)                /* -mmin +N/-N: compared in seconds */
            return n->cmp > 0 ? age > n->n * 60 : age < n->n * 60;
        long long k = age >= 0 ? age / n->unit : -((-age + n->unit - 1) / n->unit);   /* whole days, truncated */
        return cmpval(k, n->n, n->cmp);
    }
    case N_NEWER: {
        long s = n->which == 'm' ? v->st.st_mtime : n->which == 'a' ? v->st.st_atime : v->st.st_ctime;
        long ns = n->which == 'm' ? v->st.st_mtime_nsec : n->which == 'a' ? v->st.st_atime_nsec : v->st.st_ctime_nsec;
        return s > n->sec || (s == n->sec && ns > n->nsec);
    }
    case N_EMPTY:
        if (S_ISREG(v->st.st_mode)) return v->st.st_size == 0;
        if (S_ISDIR(v->st.st_mode)) {
            int k;
            char **names = cb_list_dir(v->path, &k);
            if (!names) return 0;
            cb_free_names(names, k);
            return k == 0;
        }
        return 0;
    case N_ACCESS: return access(v->path, n->which) == 0;
    case N_PERM: {
        unsigned m = v->st.st_mode & 07777, want = (unsigned)n->n;
        return n->which == '-' ? (m & want) == want : n->which == '/' ? (want == 0 || (m & want) != 0) : m == want;
    }
    case N_LINKS: return cmpval((long long)v->st.st_nlink, n->n, n->cmp);
    case N_PRINT: cb_outs(v->path); cb_outc('\n'); return 1;
    case N_PRINT0: cb_outs(v->path); cb_outc(0); return 1;
    case N_PRINTF: print_escaped(n->s, v); return 1;
    case N_PRUNE: if (!o_depth) v->prune = 1; return 1;
    case N_QUIT: quitting = 1; return 1;
    case N_DELETE:
        if ((S_ISDIR(v->st.st_mode) ? rmdir(v->path) : unlink(v->path)) < 0 && strcmp(v->path, ".")) {
            cb_flush();
            fprintf(stderr, "find: cannot delete '%s': %s\n", v->path, strerror(errno));
            rc = 1;
            return 0;
        }
        return 1;
    case N_EXEC: {
        const char *target = v->path;
        char *dir = NULL, *rel = NULL;
        if (n->dir) {
            dir = dir_of(v->path);
            base_name(v->path, buf, sizeof buf);
            rel = cb_join(".", buf);
            target = rel;
        }
        if (n->plus) {
            if (n->dir && n->batch_dir && strcmp(n->batch_dir, dir)) exec_flush(n);
            size_t len = strlen(target) + 1 + sizeof(char *);
            if (n->nbatch && n->batch_bytes + len > 128 * 1024) exec_flush(n);
            if (n->nbatch == n->capbatch) {
                n->capbatch = n->capbatch ? n->capbatch * 2 : 64;
                n->batch = realloc(n->batch, (size_t)n->capbatch * sizeof *n->batch);
                if (!n->batch) fail("%s", "out of memory");
            }
            n->batch[n->nbatch++] = strdup(target);
            n->batch_bytes += len;
            if (n->dir && !n->batch_dir) n->batch_dir = strdup(dir);
            free(dir);
            free(rel);
            return 1;
        }
        char **argv = malloc((size_t)(n->argc + 1) * sizeof *argv);
        if (!argv) fail("%s", "out of memory");
        for (int i = 0; i < n->argc; i++) {
            const char *w = n->argv[i], *hit = strstr(w, "{}");
            if (!hit) { argv[i] = strdup(w); continue; }
            /* every {} in the word becomes the path (GNU) */
            size_t tl = strlen(target), cnt = 0;
            for (const char *q = w; (q = strstr(q, "{}")); q += 2) cnt++;
            char *out = malloc(strlen(w) + cnt * tl + 1), *o = out;
            if (!out) fail("%s", "out of memory");
            for (const char *q = w; *q;) {
                if (q[0] == '{' && q[1] == '}') { memcpy(o, target, tl); o += tl; q += 2; }
                else *o++ = *q++;
            }
            *o = 0;
            argv[i] = out;
        }
        argv[n->argc] = NULL;
        int status = n->dir ? cb_run_in(argv, dir) : cb_run(argv, 0);
        for (int i = 0; i < n->argc; i++) free(argv[i]);
        free(argv);
        free(dir);
        free(rel);
        return status == 0;
    }
    }
    return 0;
}

static void exec_flush(struct node *n) {
    if (!n->nbatch) return;
    char **argv = malloc((size_t)(n->argc + n->nbatch + 1) * sizeof *argv);
    if (!argv) fail("%s", "out of memory");
    int k = 0;
    for (int i = 0; i < n->argc; i++) {
        if (i == n->argc - 1 && !strcmp(n->argv[i], "{}")) break;
        argv[k++] = n->argv[i];
    }
    for (int i = 0; i < n->nbatch; i++) argv[k++] = n->batch[i];
    argv[k] = NULL;
    int status = n->dir ? cb_run_in(argv, n->batch_dir) : cb_run(argv, 0);
    if (status) rc = 1;
    for (int i = 0; i < n->nbatch; i++) free(n->batch[i]);
    n->nbatch = 0;
    n->batch_bytes = 0;
    free((void *)n->batch_dir);
    n->batch_dir = NULL;
    free(argv);
}

static void print_escaped(const char *f, struct visit *v) {
    char buf[PATH_MAX], num[64];
    for (; *f; f++) {
        if (*f == '\\' && f[1]) {
            f++;
            switch (*f) {
            case 'n': cb_outc('\n'); break;
            case 't': cb_outc('\t'); break;
            case '0': cb_outc(0); break;
            case '\\': cb_outc('\\'); break;
            default: cb_outc('\\'); cb_outc(*f);
            }
            continue;
        }
        if (*f != '%' || !f[1]) { cb_outc(*f); continue; }
        f++;
        switch (*f) {
        case '%': cb_outc('%'); break;
        case 'p': cb_outs(v->path); break;
        case 'f': cb_outs(base_name(v->path, buf, sizeof buf)); break;
        case 'h': {
            char *d = dir_of(v->path);
            cb_outs(strchr(v->path, '/') ? d : ".");
            free(d);
            break;
        }
        case 'P': {
            size_t sl = strlen(v->start);
            const char *p = v->path;
            if (!strncmp(p, v->start, sl)) { p += sl; while (*p == '/') p++; }
            cb_outs(p);
            break;
        }
        case 's': cb_outnum((unsigned long long)v->st.st_size); break;
        case 'd': cb_outnum((unsigned long long)v->depth); break;
        case 'k': cb_outnum((unsigned long long)(v->st.st_blocks + 1) / 2); break;
        case 'm': snprintf(num, sizeof num, "%o", v->st.st_mode & 07777); cb_outs(num); break;
        case 'y': {
            unsigned m = v->st.st_mode;
            cb_outc(S_ISREG(m) ? 'f' : S_ISDIR(m) ? 'd' : S_ISLNK(m) ? 'l' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : S_ISBLK(m) ? 'b' : 'c');
            break;
        }
        case 'T': case 'A': case 'C':
            if (f[1] == '@') {
                long s = *f == 'T' ? v->st.st_mtime : *f == 'A' ? v->st.st_atime : v->st.st_ctime;
                long ns = *f == 'T' ? v->st.st_mtime_nsec : *f == 'A' ? v->st.st_atime_nsec : v->st.st_ctime_nsec;
                snprintf(num, sizeof num, "%ld.%09ld0", s, ns);
                cb_outs(num);
                f++;
                break;
            }
            fail("%s", "-printf: only %T@, %A@ and %C@ of the time directives are supported");
            break;
        default:
            fail("-printf: unsupported directive %%%s", (char[]){ *f, 0 });
        }
    }
}

static struct node *expr;

static void walk(const char *path, const char *start, int depth) {
    struct visit v;
    memset(&v, 0, sizeof v);
    v.path = path;
    v.start = start;
    v.depth = depth;
    int follow = o_follow || (o_follow_cmd && depth == 0);
    if ((follow ? stat(path, &v.st) : lstat(path, &v.st)) < 0) {
        if (follow && lstat(path, &v.st) == 0) goto got;    /* a dangling link: report it as a link */
        cb_flush();
        fprintf(stderr, "find: '%s': %s\n", path, strerror(errno));
        rc = 1;
        return;
    }
got:
    if (!o_depth && depth >= o_mindepth) eval(expr, &v);
    if (quitting) return;
    if (S_ISDIR(v.st.st_mode) && depth < o_maxdepth && !v.prune) {
        int n;
        char **names = cb_list_dir(path, &n);
        if (!names) {
            cb_flush();
            fprintf(stderr, "find: '%s': %s\n", path, strerror(errno));
            rc = 1;
        } else {
            for (int i = 0; i < n && !quitting; i++) {
                char *child = cb_join(path, names[i]);
                walk(child, start, depth + 1);
                free(child);
            }
            cb_free_names(names, n);
        }
    }
    if (o_depth && depth >= o_mindepth && !quitting) eval(expr, &v);
}

int find_main(int argc, char **argv) {
    av = argv;
    ac = argc;
    ai = 1;
    now = time(NULL);
    while (ai < ac && (!strcmp(av[ai], "-L") || !strcmp(av[ai], "-H") || !strcmp(av[ai], "-P"))) {
        o_follow = av[ai][1] == 'L';
        o_follow_cmd = av[ai][1] == 'H';
        ai++;
    }
    int first_path = ai;
    while (ai < ac && !(av[ai][0] == '-' && av[ai][1]) && strcmp(av[ai], "(") && strcmp(av[ai], "!")) ai++;
    int last_path = ai;
    if (ai < ac) expr = parse_or();
    if (ai < ac) fail("invalid expression; you have used a binary operator '%s' with nothing before it.", av[ai]);
    if (!expr) expr = mk(N_TRUE);
    if (!have_action) {
        struct node *n = mk(N_AND);
        n->l = expr;
        n->r = mk(N_PRINT);
        expr = n;
    }
    if (first_path == last_path) walk(".", ".", 0);
    for (int i = first_path; i < last_path && !quitting; i++) walk(argv[i], argv[i], 0);
    for (int i = 0; i < nexecs; i++) exec_flush(execs[i]);
    if (cb_out_failed()) return 1;
    return rc;
}
