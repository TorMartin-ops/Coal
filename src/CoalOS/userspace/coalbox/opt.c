/* GNU-style option parsing for the applets that agents drive hardest: options may follow operands
 * (`grep -rn x . --include='*.py'`), long options take `--name=value` or `--name value` and may be abbreviated
 * to any unambiguous prefix, and `--` ends the options.
 *
 * The first call reorders argv in place: argv[0], the options (each with its separate argument, if any), then the
 * operands in their original order. If the command line had `--`, it stays between the options and the operands.
 * When cb_getopt returns -1, argv[cb_optind..argc) are the operands. A leading '+' in shorts stops at the first
 * operand (POSIX), for applets whose operands are a command line (xargs). */

#include "cb.h"

char *cb_optarg;
int cb_optind, cb_optopt;
static int pos, end;
int cb_optpos_get(void) { return pos; }                    /* pos: inside a cluster of short options; end: first operand */

static const struct cb_longopt *find_long(const char *name, size_t len, const struct cb_longopt *longs, int *ambiguous) {
    const struct cb_longopt *hit = NULL;
    *ambiguous = 0;
    for (const struct cb_longopt *l = longs; l && l->name; l++) {
        if (strncmp(l->name, name, len)) continue;
        if (strlen(l->name) == len) return l;                   /* exact beats prefix */
        if (hit && hit->val != l->val) *ambiguous = 1;
        hit = l;
    }
    return *ambiguous ? NULL : hit;
}

static int short_takes_arg(const char *shorts, int c) {     /* "x:" required; "x::" optional, glued only */
    const char *o = c != ':' && c != '+' ? strchr(shorts, c) : NULL;
    return o && o[1] == ':' && o[2] != ':';
}

/* Does the option word a consume the next word as its argument? */
static int consumes_next(const char *a, const char *shorts, const struct cb_longopt *longs) {
    if (a[1] == '-') {
        const char *eq = strchr(a, '=');
        int amb;
        const struct cb_longopt *l = find_long(a + 2, eq ? (size_t)(eq - a - 2) : strlen(a + 2), longs, &amb);
        return l && l->has_arg == 1 && !eq;
    }
    for (const char *p = a + 1; *p; p++) {
        if (short_takes_arg(shorts, *p)) return !p[1];
        const char *o = *p != ':' && *p != '+' ? strchr(shorts, *p) : NULL;
        if (o && o[1] == ':') return 0;                 /* optional argument: the rest of the word is it */
    }
    return 0;
}

static void permute(int argc, char **argv, const char *shorts, const struct cb_longopt *longs) {
    char **v = malloc((size_t)argc * sizeof *v), **ops = malloc((size_t)argc * sizeof *ops);
    if (!v || !ops) { fputs("out of memory\n", stderr); exit(2); }
    int nv = 0, nops = 0, i = 1, dashdash = 0;
    for (; i < argc; i++) {
        char *a = argv[i];
        if (!strcmp(a, "--")) { dashdash = 1; i++; break; }
        if (a[0] != '-' || !a[1]) {
            if (shorts[0] == '+') break;
            ops[nops++] = a;
            continue;
        }
        v[nv++] = a;
        if (consumes_next(a, shorts, longs) && i + 1 < argc) v[nv++] = argv[++i];
    }
    int k = 1;
    for (int j = 0; j < nv; j++) argv[k++] = v[j];
    end = k;
    if (dashdash) argv[k++] = "--";
    for (int j = 0; j < nops; j++) argv[k++] = ops[j];
    for (; i < argc; i++) argv[k++] = argv[i];          /* k <= i: nothing unread is overwritten */
    free(v);
    free(ops);
}

static int bad(const char *fmt, const char *what) {
    fflush(stdout);
    fprintf(stderr, fmt, prog, what);
    return '?';
}

int cb_getopt(int argc, char **argv, const char *shorts, const struct cb_longopt *longs) {
    if (!cb_optind) {
        char **copy = malloc((size_t)(argc + 1) * sizeof *copy);
        if (!copy) { fputs("out of memory\n", stderr); exit(2); }
        memcpy(copy, argv, (size_t)argc * sizeof *copy);
        copy[argc] = NULL;
        permute(argc, copy, shorts, longs);
        memcpy(argv, copy, (size_t)argc * sizeof *argv);
        free(copy);
        cb_optind = 1;
        pos = 0;
    }
    cb_optarg = NULL;
    if (!pos) {
        if (cb_optind >= end) {
            if (cb_optind < argc && !strcmp(argv[cb_optind], "--")) cb_optind++;
            return -1;
        }
        char *a = argv[cb_optind];
        if (a[1] == '-') {                                       /* --long[=value] */
            const char *name = a + 2, *eq = strchr(name, '=');
            size_t len = eq ? (size_t)(eq - name) : strlen(name);
            int amb;
            const struct cb_longopt *l = find_long(name, len, longs, &amb);
            cb_optind++;
            cb_optopt = 0;
            if (!l) return bad(amb ? "%s: option '%s' is ambiguous\n" : "%s: unrecognized option '%s'\n", a);
            if (l->has_arg == 0 && eq) {
                fflush(stdout);
                fprintf(stderr, "%s: option '--%s' doesn't allow an argument\n", prog, l->name);
                return '?';
            }
            if (eq) cb_optarg = (char *)eq + 1;
            else if (l->has_arg == 1) {
                if (cb_optind >= end) {
                    fflush(stdout);
                    fprintf(stderr, "%s: option '--%s' requires an argument\n", prog, l->name);
                    return '?';
                }
                cb_optarg = argv[cb_optind++];
            }
            return l->val;
        }
        pos = 1;
    }
    char *a = argv[cb_optind];
    int c = (unsigned char)a[pos++], last = !a[pos];
    cb_optopt = c;
    const char *o = c != ':' && c != '+' ? strchr(shorts, c) : NULL;
    if (!o) {
        if (last) { pos = 0; cb_optind++; }
        char s[2] = { (char)c, 0 };
        return bad("%s: invalid option -- '%s'\n", s);
    }
    if (o[1] == ':' && o[2] == ':') {                         /* optional argument: only glued (-l5) */
        cb_optarg = last ? NULL : a + pos;
        pos = 0;
        cb_optind++;
    } else if (o[1] == ':') {
        if (!last) cb_optarg = a + pos;
        else if (cb_optind + 1 < end) cb_optarg = argv[++cb_optind];
        else {
            pos = 0;
            cb_optind++;
            char s[2] = { (char)c, 0 };
            return bad("%s: option requires an argument -- '%s'\n", s);
        }
        pos = 0;
        cb_optind++;
    } else if (last) {
        pos = 0;
        cb_optind++;
    }
    return c;
}
