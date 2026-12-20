/* Fast byte I/O for the text applets: a large output buffer, SSE2 memchr, a substring search and a line reader that
 * hands out lines in place (no copy, no allocation per line). Everything here is binary safe: a line may hold NULs. */

#include "cb.h"

/* --- output --- */

static char obuf[32768];
static size_t olen;
static int out_err, registered;

void cb_flush(void) {
    if (olen && !out_err && cb_write_all(1, obuf, olen) < 0) out_err = 1;
    olen = 0;
}

static void on_exit_flush(void) { cb_flush(); }

void cb_out(const void *p, size_t n) {
    if (!registered) {
        registered = 1;
        fflush(stdout);                 /* anything printed with stdio before comes first */
        atexit(on_exit_flush);
    }
    if (olen + n > sizeof obuf) {
        cb_flush();
        if (n >= sizeof obuf) {
            if (!out_err && cb_write_all(1, p, n) < 0) out_err = 1;
            return;
        }
    }
    memcpy(obuf + olen, p, n);
    olen += n;
}

void cb_outs(const char *s) { cb_out(s, strlen(s)); }
void cb_outc(int c) { char ch = (char)c; cb_out(&ch, 1); }

void cb_outnum(unsigned long long v) {
    char b[24];
    int i = sizeof b;
    do b[--i] = (char)('0' + v % 10); while (v /= 10);
    cb_out(b + i, sizeof b - (size_t)i);
}

void cb_printf(const char *fmt, ...) {
    char b[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(b, sizeof b, fmt, ap);
    va_end(ap);
    if (n > 0) cb_out(b, (size_t)n < sizeof b ? (size_t)n : sizeof b - 1);
}

int cb_out_failed(void) {
    cb_flush();
    return out_err;
}

/* --- searching --- */

typedef char v16 __attribute__((vector_size(16)));

void *cb_memchr(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    while (n && ((unsigned long)p & 15)) {
        if (*p == (unsigned char)c) return (void *)p;
        p++, n--;
    }
    v16 needle = (v16){ (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c,
                        (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c };
    while (n >= 16) {
        v16 block = *(const v16 *)p;
        int mask = __builtin_ia32_pmovmskb128((v16)(block == needle));
        if (mask) return (void *)(p + __builtin_ctz((unsigned)mask));
        p += 16, n -= 16;
    }
    for (; n; p++, n--)
        if (*p == (unsigned char)c) return (void *)p;
    return NULL;
}

void *cb_memrchr(const void *s, int c, size_t n) {
    const unsigned char *p = (const unsigned char *)s + n;
    while (n--)
        if (*--p == (unsigned char)c) return (void *)p;
    return NULL;
}

static inline unsigned popcount16(unsigned x) {   /* no libgcc: __builtin_popcount would call it */
    x = x - ((x >> 1) & 0x5555u);
    x = (x & 0x3333u) + ((x >> 2) & 0x3333u);
    x = (x + (x >> 4)) & 0x0f0fu;
    return (x + (x >> 8)) & 0x1fu;
}

size_t cb_count_byte(const void *s, int c, size_t n) {
    const unsigned char *p = s;
    size_t k = 0;
    while (n && ((unsigned long)p & 15)) {
        k += *p++ == (unsigned char)c;
        n--;
    }
    v16 needle = (v16){ (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c,
                        (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c, (char)c };
    while (n >= 16) {
        k += popcount16((unsigned)__builtin_ia32_pmovmskb128((v16)(*(const v16 *)p == needle)));
        p += 16, n -= 16;
    }
    for (; n; n--) k += *p++ == (unsigned char)c;
    return k;
}

/* How common each byte is in source trees, 0 = rarest .. 255 = most common: ranks of the byte counts over the
 * 6725 files of Django 4.2.16 (the agent benchmark's corpus; Python, docs, templates, some binary). Used to pick the
 * byte of a needle that memchr will stop on least often. */
static const unsigned char byte_rank[256] = {
    246, 154, 100, 120, 160, 105, 133, 115, 108, 166, 244,  79,  96,  75,  77,  78,
     91,  62,  86,  69,  76,  72,  82,  83,  53,  45,  42,  55,  61,  43,  52,  49,
    255,  98, 242, 197,  63, 214, 114, 195, 231, 230, 158, 170, 229, 223, 237, 213,
    241, 220, 212, 199, 203, 185, 180, 174, 182, 205, 224, 149, 175, 227, 189,  94,
    134, 206, 163, 207, 200, 211, 202, 151, 148, 196, 104, 106, 184, 204, 188, 178,
    192,  97, 191, 208, 216, 161, 145, 121,  57, 129,  46, 186, 193, 187,  37, 232,
    219, 251, 228, 238, 243, 254, 235, 236, 233, 248, 215, 218, 245, 240, 247, 250,
    234, 198, 249, 252, 253, 239, 222, 221, 210, 226, 169, 171,  74, 172, 147,  16,
    194, 162, 164, 177, 136, 118, 125, 113, 131,  58,  92, 107, 111, 138,  38,  64,
     70,  60,  47,  51,  84, 146,  80,  65,  89, 124,  68,  88, 130, 112, 102,  95,
     93, 142,  41,  85, 168, 126, 137, 153, 144, 117, 116,  87,  73,  99, 109, 140,
    190, 157, 150, 143, 167, 176,  90, 101, 179, 128, 135, 141, 127, 159, 165, 132,
     44,   1,  39, 181, 122, 119,  15,   8,  22,  34,   0,  11,   5,  13, 155, 103,
    225, 209,  54,  59,  27, 139,  48, 152, 201, 183,  66, 123,   2,  17,  30,  19,
    217, 173, 156, 110,  33,  71,  56,  40,  35,  36,  28,  50,  67,  32,   9,  31,
      4,  18,  29,  24,   6,  25,  10,  21,  14,  12,   7,  20,   3,  26,  23,  81,
};

/* A compiled fixed string: the rarest byte is located with memchr, then the whole needle is compared. With fold,
 * ASCII letters match either case. */
void cb_fixed_init(struct cb_fixed *f, const char *needle, size_t n, int fold) {
    f->s = needle;
    f->n = n;
    f->fold = fold;
    size_t best = 0;
    int score = 1 << 20;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)needle[i];
        int sc = byte_rank[c];
        if (fold && isalpha(c)) {                   /* a folded letter costs two scans */
            int a = byte_rank[tolower(c)], u = byte_rank[toupper(c)];
            sc = (a > u ? a : u) + 128;
        }
        if (sc < score) score = sc, best = i;
    }
    f->rare = best;
}

static int same(const struct cb_fixed *f, const unsigned char *p) {
    if (!f->fold) return !memcmp(p, f->s, f->n);
    for (size_t i = 0; i < f->n; i++)
        if (tolower(p[i]) != tolower((unsigned char)f->s[i])) return 0;
    return 1;
}

const char *cb_fixed_find(const struct cb_fixed *f, const char *hay, size_t n) {
    if (!f->n) return hay;
    if (n < f->n) return NULL;
    const unsigned char *h = (const unsigned char *)hay, *last = h + n - f->n;
    unsigned char rc = (unsigned char)f->s[f->rare];
    const unsigned char *p = h + f->rare, *lim = last + f->rare;
    if (f->fold && isalpha(rc)) {
        unsigned char lo = (unsigned char)tolower(rc), up = (unsigned char)toupper(rc);
        while (p <= lim) {
            const unsigned char *a = cb_memchr(p, lo, (size_t)(lim - p + 1)), *b = cb_memchr(p, up, a ? (size_t)(a - p) : (size_t)(lim - p + 1));
            const unsigned char *q = b ? b : a;
            if (!q) return NULL;
            if (same(f, q - f->rare)) return (const char *)(q - f->rare);
            p = q + 1;
        }
        return NULL;
    }
    while (p <= lim) {
        const unsigned char *q = cb_memchr(p, rc, (size_t)(lim - p + 1));
        if (!q) return NULL;
        if (same(f, q - f->rare)) return (const char *)(q - f->rare);
        p = q + 1;
    }
    return NULL;
}

/* --- line reader --- */

int cb_lr_open(struct cb_lr *r, const char *path) {
    memset(r, 0, sizeof *r);
    r->fd = !path || !strcmp(path, "-") ? 0 : open(path, O_RDONLY);
    r->sep = '\n';
    if (r->fd < 0) return -1;
    r->cap = 65536;
    r->buf = malloc(r->cap);
    if (!r->buf) { if (r->fd > 0) close(r->fd); return -1; }
    return 0;
}

void cb_lr_close(struct cb_lr *r) {
    if (r->fd > 0) close(r->fd);
    free(r->buf);
    r->buf = NULL;
}

/* Reads more input behind what is unread; returns bytes read, 0 at end, -1 on error. */
ssize_t cb_lr_fill(struct cb_lr *r) {
    if (r->eof) return 0;
    if (r->pos) {
        memmove(r->buf, r->buf + r->pos, r->len - r->pos);
        r->len -= r->pos;
        r->pos = 0;
    }
    if (r->len == r->cap) {
        char *nb = realloc(r->buf, r->cap * 2);
        if (!nb) return -1;
        r->buf = nb;
        r->cap *= 2;
    }
    for (;;) {
        ssize_t n = read(r->fd, r->buf + r->len, r->cap - r->len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { r->err = errno; r->eof = 1; return -1; }
        if (n == 0) r->eof = 1;
        r->len += (size_t)n;
        return n;
    }
}

/* The next line, without its separator: *len bytes at the returned pointer, valid until the next call. *nl tells
 * whether the separator was there (a last line may lack it). NULL at the end. */
char *cb_lr_next(struct cb_lr *r, size_t *len, int *nl) {
    for (;;) {
        char *s = r->buf + r->pos;
        size_t avail = r->len - r->pos;
        char *e = cb_memchr(s + r->scanned, r->sep, avail - r->scanned);
        if (e) {
            *len = (size_t)(e - s);
            *nl = 1;
            r->pos += *len + 1;
            r->scanned = 0;
            return s;
        }
        r->scanned = avail;
        if (r->eof) {
            if (!avail) return NULL;
            *len = avail;
            *nl = 0;
            r->pos = r->len;
            r->scanned = 0;
            return s;
        }
        if (cb_lr_fill(r) < 0 && !r->eof) return NULL;
    }
}

/* Reads a whole file (or stdin for NULL or "-") into a malloc'd buffer with a NUL after it. */
char *cb_read_all(const char *path, size_t *len) {
    struct cb_lr r;
    if (cb_lr_open(&r, path) < 0) return NULL;
    while (cb_lr_fill(&r) > 0) {}
    if (r.err) { errno = r.err; cb_lr_close(&r); return NULL; }
    if (r.fd > 0) close(r.fd);
    char *b = realloc(r.buf, r.len + 1);
    if (!b) b = r.buf;
    b[r.len] = 0;
    *len = r.len;
    return b;
}

/* --- running commands (find -exec, xargs) --- */

#include <libc/sys/wait.h>

/* Runs argv (searched in PATH) and waits for it. Returns its exit status, 128+N if killed by signal N, 126 if it
 * could not be executed, 127 if it was not found. With stdin_null, its stdin is /dev/null. */
static int run_impl(char **argv, int stdin_null, const char *dir);

int cb_run(char **argv, int stdin_null) { return run_impl(argv, stdin_null, NULL); }
int cb_run_in(char **argv, const char *dir) { return run_impl(argv, 0, dir); }

static int run_impl(char **argv, int stdin_null, const char *dir) {
    cb_flush();
    fflush(stdout);
    pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "%s: cannot fork: %s\n", prog, strerror(errno));
        return 126;
    }
    if (pid == 0) {
        if (stdin_null) {
            int fd = open("/dev/null", O_RDONLY);
            if (fd >= 0 && fd != 0) { dup2(fd, 0); close(fd); }
        }
        if (dir && chdir(dir) < 0) {
            fprintf(stderr, "%s: cannot change to '%s': %s\n", prog, dir, strerror(errno));
            _exit(126);
        }
        execvp(argv[0], argv);
        int e = errno;
        if (e == ENOENT && !strchr(argv[0], '/') && cb_is_applet(argv[0])) {
            /* no program of that name on PATH: the applet, as sh runs it */
            int n = 0;
            while (argv[n]) n++;
            char **cv = malloc((size_t)(n + 2) * sizeof *cv);
            if (cv) {
                cv[0] = "coalbox";
                memcpy(cv + 1, argv, (size_t)(n + 1) * sizeof *cv);
                execv("/bin/coalbox", cv);
            }
        }
        fprintf(stderr, "%s: '%s': %s\n", prog, argv[0], strerror(e));
        _exit(e == ENOENT ? 127 : 126);
    }
    int st;
    while (waitpid(pid, &st, 0) < 0)
        if (errno != EINTR) return 126;
    if (WIFSIGNALED(st)) return 128 + WTERMSIG(st);
    return WEXITSTATUS(st);
}
