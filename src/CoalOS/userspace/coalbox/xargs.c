/* xargs: build and run command lines from standard input, as GNU xargs does.
 *
 *   xargs [-0rtx] [-d DELIM] [-n MAX-ARGS] [-L MAX-LINES] [-I REPLACE] [-s MAX-CHARS] [-P N] [-a FILE] [-E EOF]
 *         [COMMAND [INITIAL-ARGS]]
 *
 * Input: blank-separated words with ' " and \ quoting (default), NUL-separated with -0, DELIM-separated with -d (no
 * quoting), or one line per command with -I (leading blanks dropped; REPLACE is replaced inside the arguments).
 * Without -r the command runs once even if there is no input. -P N is accepted and the commands run one after
 * another (any order is a valid outcome of a parallel run). The command defaults to echo.
 * Exit status: 0; 123 if a command exited 1..125; 124 if one exited 255 (xargs stops); 125 if one was killed;
 * 126 if it could not run; 127 if it was not found; 1 for bad options or unbalanced quotes. */

#include "cb.h"

static int o_null, o_delim = -1, o_norun, o_trace, o_exit_on_size;
static long o_maxargs, o_maxlines, o_maxchars = 128 * 1024;
static const char *o_replace, *o_eof;
static char **base;
static int nbase;
static int status;

static struct { char *buf; size_t len, cap, pos; int fd, eof; } in;

static int getch(void) {
    if (in.pos == in.len) {
        if (in.eof) return -1;
        if (!in.buf) {
            in.cap = 65536;
            in.buf = malloc(in.cap);
            if (!in.buf) { fputs("xargs: out of memory\n", stderr); exit(1); }
        }
        ssize_t r;
        do r = read(in.fd, in.buf, in.cap); while (r < 0 && errno == EINTR);
        if (r <= 0) { in.eof = 1; return -1; }
        in.len = (size_t)r;
        in.pos = 0;
    }
    return (unsigned char)in.buf[in.pos++];
}

struct word { char *s; size_t n, cap; };

static int quote_failed;

/* GNU: the commands for the words before the bad quote still run; then xargs exits with status 1. */
static int quote_error(int quote) {
    fprintf(stderr, "xargs: unmatched %s quote; by default quotes are special to xargs unless you use the -0 option\n",
            quote == '"' ? "double" : "single");
    quote_failed = 1;
    in.eof = 1;
    in.pos = in.len;
    return 0;
}

static void wadd(struct word *w, int c) {
    if (w->n + 2 > w->cap) {
        w->cap = w->cap ? w->cap * 2 : 64;
        w->s = realloc(w->s, w->cap);
        if (!w->s) { fputs("xargs: out of memory\n", stderr); exit(1); }
    }
    w->s[w->n++] = (char)c;
    w->s[w->n] = 0;
}

/* Reads the next argument. Returns 1 with *w filled, 0 at the end. *eol: the word ended a line (for -L). */
static int next_word(struct word *w, int *eol) {
    w->n = 0;
    if (w->s) w->s[0] = 0;
    *eol = 0;
    int c;
    if (o_null || o_delim >= 0) {
        int sep = o_null ? 0 : o_delim;
        int got = 0;
        while ((c = getch()) >= 0) {
            got = 1;
            if (c == sep) { *eol = 1; return 1; }
            wadd(w, c);
        }
        if (got) wadd(w, 0), w->n--;
        return got;
    }
    if (o_replace) {                                /* -I: a whole line, leading blanks dropped */
        do c = getch(); while (c == ' ' || c == '\t');
        if (c < 0) return 0;
        while (c >= 0 && c != '\n') { wadd(w, c); c = getch(); }
        if (!w->s) wadd(w, 0), w->n = 0;
        *eol = 1;
        return 1;
    }
    for (;;) {                                      /* skip blanks; a newline counts as the end of a line */
        c = getch();
        if (c == '\n') continue;
        if (c != ' ' && c != '\t') break;
    }
    if (c < 0) return 0;
    int quote = 0;
    for (;;) {
        if (c < 0) {
            if (quote) return quote_error(quote);
            break;
        }
        if (quote) {
            if (c == quote) quote = 0;
            else if (c == '\n') return quote_error(quote);
            else wadd(w, c);
        } else if (c == '\'' || c == '"') {
            quote = c;
        } else if (c == '\\') {
            c = getch();
            if (c >= 0) wadd(w, c);
        } else if (c == ' ' || c == '\t') {
            break;
        } else if (c == '\n') {
            *eol = 1;
            break;
        } else {
            wadd(w, c);
        }
        c = getch();
    }
    if (!w->s) wadd(w, 0), w->n = 0;
    if (!*eol && c >= 0) {                          /* a blank: does the line end before the next word? */
        while (in.pos < in.len && (in.buf[in.pos] == ' ' || in.buf[in.pos] == '\t')) in.pos++;
        if (in.pos < in.len && in.buf[in.pos] == '\n') *eol = 1;
    }
    return 1;
}

static void run(char **argv) {
    if (o_trace) {
        for (int i = 0; argv[i]; i++) fprintf(stderr, "%s%s", i ? " " : "", argv[i]);
        fputc('\n', stderr);
    }
    int r = cb_run(argv, 1);
    if (r == 0) return;
    if (r == 127) { status = 127; exit(127); }
    if (r == 126) { status = 126; exit(126); }
    if (r == 255) {
        fprintf(stderr, "xargs: %s: exited with status 255; aborting\n", argv[0]);
        exit(124);
    }
    if (r > 128) {
        fprintf(stderr, "xargs: %s: terminated by signal %d\n", argv[0], r - 128);
        exit(125);
    }
    status = 123;
}

static char *replace_all(const char *s, const char *what, const char *with) {
    size_t wl = strlen(what), tl = strlen(with), cnt = 0;
    for (const char *q = s; wl && (q = strstr(q, what)); q += wl) cnt++;
    char *out = malloc(strlen(s) + cnt * tl + 1), *o = out;
    if (!out) { fputs("xargs: out of memory\n", stderr); exit(1); }
    for (const char *q = s; *q;) {
        if (wl && !strncmp(q, what, wl)) { memcpy(o, with, tl); o += tl; q += wl; }
        else *o++ = *q++;
    }
    *o = 0;
    return out;
}

static const struct cb_longopt longs[] = {
    { "null", 0, '0' }, { "delimiter", 1, 'd' }, { "max-args", 1, 'n' }, { "max-lines", 1, 'L' },
    { "replace", 2, 'i' }, { "max-chars", 1, 's' }, { "max-procs", 1, 'P' }, { "no-run-if-empty", 0, 'r' },
    { "verbose", 0, 't' }, { "exit", 0, 'x' }, { "arg-file", 1, 'a' }, { "eof", 2, 'e' }, { NULL, 0, 0 },
};

static int delim_char(const char *s) {
    if (s[0] == '\\' && s[1]) {
        switch (s[1]) {
        case 'n': return '\n';
        case 't': return '\t';
        case '0': return 0;
        case '\\': return '\\';
        case 'x': return (int)strtol(s + 2, NULL, 16);
        }
        return -1;
    }
    return s[1] ? -1 : (unsigned char)s[0];
}

int xargs_main(int argc, char **argv) {
    int c;
    in.fd = 0;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "+0d:n:L:l::I:i::s:P:rtxa:E:e::p", longs)) != -1) {
        switch (c) {
        case '0': o_null = 1; break;
        case 'd':
            o_delim = delim_char(cb_optarg);
            if (o_delim < 0) { fprintf(stderr, "xargs: invalid input delimiter specification %s\n", cb_optarg); return 1; }
            break;
        case 'n': o_maxargs = strtol(cb_optarg, NULL, 10); if (o_maxargs < 1) { fputs("xargs: value for -n option should be >= 1\n", stderr); return 1; } break;
        case 'L': o_maxlines = strtol(cb_optarg, NULL, 10); break;
        case 'l': o_maxlines = cb_optarg ? strtol(cb_optarg, NULL, 10) : 1; break;
        case 'I': o_replace = cb_optarg; break;
        case 'i': o_replace = cb_optarg ? cb_optarg : "{}"; break;
        case 's': o_maxchars = strtol(cb_optarg, NULL, 10); break;
        case 'P': break;
        case 'r': o_norun = 1; break;
        case 't': o_trace = 1; break;
        case 'x': o_exit_on_size = 1; break;
        case 'a':
            in.fd = open(cb_optarg, O_RDONLY);
            if (in.fd < 0) { fprintf(stderr, "xargs: Cannot open input file '%s': %s\n", cb_optarg, strerror(errno)); return 1; }
            break;
        case 'E': case 'e': o_eof = cb_optarg; break;
        case 'p': fputs("xargs: -p (interactive) is not supported here\n", stderr); return 1;
        default:
            fputs("Try 'xargs --help' for more information.\n", stderr);
            return 1;
        }
    }
    static char *echo[] = { "echo", NULL };
    base = cb_optind < argc ? argv + cb_optind : echo;
    nbase = cb_optind < argc ? argc - cb_optind : 1;
    struct word w = { 0 };
    int eol;
    if (o_replace) {                                /* one command per input line */
        int ran = 0;
        while (next_word(&w, &eol)) {
            if (o_eof && !strcmp(w.s, o_eof)) break;
            char **v = malloc((size_t)(nbase + 1) * sizeof *v);
            if (!v) return 1;
            for (int i = 0; i < nbase; i++) v[i] = replace_all(base[i], o_replace, w.s);
            v[nbase] = NULL;
            run(v);
            for (int i = 0; i < nbase; i++) free(v[i]);
            free(v);
            ran = 1;
        }
        (void)ran;
        return status;
    }
    size_t base_bytes = 0;
    for (int i = 0; i < nbase; i++) base_bytes += strlen(base[i]) + 1;
    char **args = malloc((size_t)(nbase + 64) * sizeof *args);
    int cap = nbase + 64, ran = 0;
    if (!args) return 1;
    int have = next_word(&w, &eol);
    if (have && o_eof && !(o_null || o_delim >= 0) && !strcmp(w.s, o_eof)) have = 0;
    for (;;) {
        int nargs = 0, lines = 0;
        size_t bytes = base_bytes;
        while (have) {
            size_t need = w.n + 1;
            if (base_bytes + need > (size_t)o_maxchars) { fputs("xargs: argument line too long\n", stderr); return 1; }
            if (nargs && bytes + need > (size_t)o_maxchars) {
                if (o_exit_on_size) { fputs("xargs: argument list too long\n", stderr); return 1; }
                break;                              /* the word starts the next command */
            }
            if (nbase + nargs + 2 > cap) {
                cap *= 2;
                args = realloc(args, (size_t)cap * sizeof *args);
                if (!args) return 1;
            }
            args[nbase + nargs++] = strdup(w.s);
            bytes += need;
            lines += eol;
            have = next_word(&w, &eol);
            if (have && o_eof && !(o_null || o_delim >= 0) && !strcmp(w.s, o_eof)) have = 0;
            if (o_maxargs && nargs >= o_maxargs) break;
            if (o_maxlines && lines >= o_maxlines) break;
        }
        if (!nargs && (ran || o_norun)) break;
        for (int i = 0; i < nbase; i++) args[i] = base[i];
        args[nbase + nargs] = NULL;
        run(args);
        ran = 1;
        for (int i = 0; i < nargs; i++) free(args[nbase + i]);
        if (!have) break;
    }
    return quote_failed ? 1 : status;
}
