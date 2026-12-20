/* sha256sum and md5sum, with GNU coreutils' output and check mode.
 *
 *   sha256sum [-bctwz] [--quiet] [--status] [--strict] [--ignore-missing] [--tag] [FILE...]
 *
 * Lines are "HASH  NAME" ("HASH *NAME" with -b); a name holding a backslash or newline is escaped and the line
 * starts with a backslash, as GNU does. -c reads such lines (also the --tag form "SHA256 (NAME) = HASH") and prints
 * "NAME: OK" or "NAME: FAILED", with GNU's warnings on stderr. Exit status 1 if a file could not be read or a check
 * failed. */

#include "cb.h"

/* --- SHA-256 (FIPS 180-4) --- */

struct sha256 { unsigned int h[8]; unsigned char buf[64]; unsigned long long len; size_t n; };

static const unsigned int K256[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_block(struct sha256 *s, const unsigned char *p) {
    unsigned int w[64], a, b, c, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (unsigned)p[4 * i] << 24 | (unsigned)p[4 * i + 1] << 16 | (unsigned)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (int i = 16; i < 64; i++) {
        unsigned s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
        unsigned s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4], f = s->h[5], g = s->h[6], h = s->h[7];
    for (int i = 0; i < 64; i++) {
        unsigned t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K256[i] + w[i];
        unsigned t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g, g = f, f = e, e = d + t1, d = c, c = b, b = a, a = t1 + t2;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e, s->h[5] += f, s->h[6] += g, s->h[7] += h;
}

static void sha256_init(struct sha256 *s) {
    static const unsigned int iv[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, iv, sizeof iv);
    s->len = 0;
    s->n = 0;
}

static void sha256_update(struct sha256 *s, const unsigned char *p, size_t n) {
    s->len += n;
    if (s->n) {
        size_t k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, n -= k;
        if (s->n < 64) return;
        sha256_block(s, s->buf);
        s->n = 0;
    }
    for (; n >= 64; p += 64, n -= 64) sha256_block(s, p);
    memcpy(s->buf, p, n);
    s->n = n;
}

static void sha256_final(struct sha256 *s, unsigned char *out) {
    unsigned long long bits = s->len * 8;
    unsigned char pad = 0x80, zero = 0, lenb[8];
    sha256_update(s, &pad, 1);
    while (s->n != 56) sha256_update(s, &zero, 1);
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (56 - 8 * i));
    sha256_update(s, lenb, 8);
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) out[4 * i + k] = (unsigned char)(s->h[i] >> (24 - 8 * k));
}

/* --- MD5 (RFC 1321) --- */

struct md5 { unsigned int h[4]; unsigned char buf[64]; unsigned long long len; size_t n; };

static void md5_block(struct md5 *s, const unsigned char *p) {
    static const unsigned int T[64] = {
        0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
        0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
        0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
        0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
        0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
        0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
        0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
        0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
    };
    static const int R[64] = { 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 5, 9, 14, 20, 5, 9, 14, 20,
                               5, 9, 14, 20, 5, 9, 14, 20, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
                               6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21 };
    unsigned int x[16], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3];
    for (int i = 0; i < 16; i++) x[i] = p[4 * i] | (unsigned)p[4 * i + 1] << 8 | (unsigned)p[4 * i + 2] << 16 | (unsigned)p[4 * i + 3] << 24;
    for (int i = 0; i < 64; i++) {
        unsigned f;
        int g;
        if (i < 16) f = (b & c) | (~b & d), g = i;
        else if (i < 32) f = (d & b) | (~d & c), g = (5 * i + 1) & 15;
        else if (i < 48) f = b ^ c ^ d, g = (3 * i + 5) & 15;
        else f = c ^ (b | ~d), g = (7 * i) & 15;
        unsigned t = d;
        d = c, c = b;
        unsigned v = a + f + T[i] + x[g];
        b = b + ((v << R[i]) | (v >> (32 - R[i])));
        a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d;
}

static void md5_init(struct md5 *s) {
    s->h[0] = 0x67452301, s->h[1] = 0xefcdab89, s->h[2] = 0x98badcfe, s->h[3] = 0x10325476;
    s->len = 0, s->n = 0;
}

static void md5_update(struct md5 *s, const unsigned char *p, size_t n) {
    s->len += n;
    while (n) {
        size_t k = 64 - s->n < n ? 64 - s->n : n;
        memcpy(s->buf + s->n, p, k);
        s->n += k, p += k, n -= k;
        if (s->n == 64) md5_block(s, s->buf), s->n = 0;
    }
}

static void md5_final(struct md5 *s, unsigned char *out) {
    unsigned long long bits = s->len * 8;
    unsigned char pad = 0x80, zero = 0, lenb[8];
    md5_update(s, &pad, 1);
    while (s->n != 56) md5_update(s, &zero, 1);
    for (int i = 0; i < 8; i++) lenb[i] = (unsigned char)(bits >> (8 * i));
    md5_update(s, lenb, 8);
    for (int i = 0; i < 4; i++)
        for (int k = 0; k < 4; k++) out[4 * i + k] = (unsigned char)(s->h[i] >> (8 * k));
}

/* --- the commands --- */

static int use_md5;
static const char *tag_name;

/* Hashes a file into hex (NUL terminated). Returns 0, or -1 with errno. */
static int hash_file(const char *name, char *hex) {
    int fd = !strcmp(name, "-") ? 0 : open(name, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) { if (fd) close(fd); errno = EISDIR; return -1; }
    static unsigned char buf[65536];
    struct sha256 s;
    struct md5 m;
    if (use_md5) md5_init(&m); else sha256_init(&s);
    for (;;) {
        ssize_t r = read(fd, buf, sizeof buf);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) { int e = errno; if (fd) close(fd); errno = e; return -1; }
        if (!r) break;
        if (use_md5) md5_update(&m, buf, (size_t)r); else sha256_update(&s, buf, (size_t)r);
    }
    if (fd) close(fd);
    unsigned char out[32];
    int n = use_md5 ? 16 : 32;
    if (use_md5) md5_final(&m, out); else sha256_final(&s, out);
    for (int i = 0; i < n; i++) snprintf(hex + 2 * i, 3, "%02x", out[i]);
    return 0;
}

static void out_name(const char *name);

/* A name in -c's report: escaped, and then marked with a leading backslash, as GNU does. */
static void out_checked(const char *name) {
    if (strchr(name, '\\') || strchr(name, '\n') || strchr(name, '\r')) cb_outc('\\');
    out_name(name);
}

static void out_name(const char *name) {
    for (const char *p = name; *p; p++) {
        if (*p == '\\') cb_outs("\\\\");
        else if (*p == '\n') cb_outs("\\n");
        else if (*p == '\r') cb_outs("\\r");
        else cb_outc(*p);
    }
}

char *strndup_cb(const char *s, size_t n);

static int o_quiet, o_status, o_strict, o_ignore_missing, o_warn, o_zero;

static char *unescape(const char *s, size_t n) {
    char *o = malloc(n + 1), *q = o;
    if (!o) exit(1);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '\\' && i + 1 < n) {
            i++;
            *q++ = s[i] == 'n' ? '\n' : s[i] == 'r' ? '\r' : s[i];
        } else *q++ = s[i];
    }
    *q = 0;
    return o;
}

static int check_file(const char *list) {
    size_t len;
    char *text = cb_read_all(list, &len);
    if (!text) {
        cb_flush();
        fprintf(stderr, "%s: %s: %s\n", prog, list, strerror(errno));
        return 1;
    }
    int hexlen = use_md5 ? 32 : 64, bad_format = 0, failed = 0, unreadable = 0, good_lines = 0, matched = 0;
    long lineno = 0;
    for (size_t p = 0; p < len;) {
        char *e = cb_memchr(text + p, '\n', len - p);
        size_t l = e ? (size_t)(e - (text + p)) : len - p;
        char *line = text + p;
        p += l + 1;
        lineno++;
        if (l && line[l - 1] == '\r') l--;
        int escaped = l && line[0] == '\\';
        const char *s = line + escaped;
        size_t sl = l - (size_t)escaped;
        char want[65], *name = NULL;
        size_t tl = strlen(tag_name);
        if (sl > tl + 2 && !strncmp(s, tag_name, tl) && s[tl] == ' ' && s[tl + 1] == '(') {   /* --tag form */
            const char *close = NULL;
            for (size_t k = sl; k-- > tl + 2;) if (!strncmp(s + k, ") = ", 4)) { close = s + k; break; }
            if (close && (size_t)(s + sl - (close + 4)) == (size_t)hexlen) {
                memcpy(want, close + 4, (size_t)hexlen);
                want[hexlen] = 0;
                name = escaped ? unescape(s + tl + 2, (size_t)(close - (s + tl + 2))) : strndup_cb(s + tl + 2, (size_t)(close - (s + tl + 2)));
            }
        } else if (sl > (size_t)hexlen + 2 && s[hexlen] == ' ' && (s[hexlen + 1] == ' ' || s[hexlen + 1] == '*')) {
            int hexok = 1;
            for (int k = 0; k < hexlen; k++) if (!isxdigit((unsigned char)s[k])) hexok = 0;
            if (hexok) {
                for (int k = 0; k < hexlen; k++) want[k] = (char)tolower((unsigned char)s[k]);
                want[hexlen] = 0;
                name = escaped ? unescape(s + hexlen + 2, sl - (size_t)hexlen - 2) : strndup_cb(s + hexlen + 2, sl - (size_t)hexlen - 2);
            }
        }
        if (!name) {
            bad_format++;
            if (o_warn) {
                cb_flush();
                fprintf(stderr, "%s: %s: %ld: improperly formatted %s checksum line\n", prog, list, lineno, use_md5 ? "MD5" : "SHA256");
            }
            continue;
        }
        good_lines++;
        char got[65];
        if (hash_file(name, got) < 0) {
            if (errno == ENOENT && o_ignore_missing) { free(name); continue; }
            cb_flush();
            fprintf(stderr, "%s: %s: %s\n", prog, name, strerror(errno));
            unreadable++;
            if (!o_status) { out_checked(name); cb_outs(": FAILED open or read\n"); }
            free(name);
            continue;
        }
        matched++;
        int ok = !strcmp(got, want);
        if (!ok) failed++;
        if (!o_status && (!ok || !o_quiet)) {
            out_checked(name);
            cb_outs(ok ? ": OK\n" : ": FAILED\n");
        }
        free(name);
    }
    free(text);
    cb_flush();
    if (!good_lines) {
        fprintf(stderr, "%s: %s: no properly formatted checksum lines found\n", prog, list);
        return 1;
    }
    if (!o_status) {
        if (bad_format) fprintf(stderr, "%s: WARNING: %d line%s improperly formatted\n", prog, bad_format, bad_format == 1 ? " is" : "s are");
        if (unreadable) fprintf(stderr, "%s: WARNING: %d listed file%s could not be read\n", prog, unreadable, unreadable == 1 ? "" : "s");
        if (failed) fprintf(stderr, "%s: WARNING: %d computed checksum%s did NOT match\n", prog, failed, failed == 1 ? "" : "s");
    }
    if (o_ignore_missing && !matched) {
        fprintf(stderr, "%s: %s: no file was verified\n", prog, list);
        return 1;
    }
    return failed || unreadable || (o_strict && bad_format) ? 1 : 0;
}

char *strndup_cb(const char *s, size_t n) {
    char *d = malloc(n + 1);
    if (!d) exit(1);
    memcpy(d, s, n);
    d[n] = 0;
    return d;
}

static int sum_main(int argc, char **argv, int md5) {
    static const struct cb_longopt longs[] = {
        { "binary", 0, 'b' }, { "check", 0, 'c' }, { "text", 0, 't' }, { "tag", 0, 'T' }, { "quiet", 0, 'q' },
        { "status", 0, 's' }, { "strict", 0, 'S' }, { "warn", 0, 'w' }, { "ignore-missing", 0, 'i' },
        { "zero", 0, 'z' }, { NULL, 0, 0 },
    };
    use_md5 = md5;
    tag_name = md5 ? "MD5" : "SHA256";
    int c, check = 0, binary = 0, tag = 0, rc = 0;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "bctwz", longs)) != -1) {
        switch (c) {
        case 'b': binary = 1; break;
        case 't': binary = 0; break;
        case 'c': check = 1; break;
        case 'T': tag = 1; break;
        case 'q': o_quiet = 1; break;
        case 's': o_status = 1; break;
        case 'S': o_strict = 1; break;
        case 'w': o_warn = 1; break;
        case 'i': o_ignore_missing = 1; break;
        case 'z': o_zero = 1; break;
        default:
            fprintf(stderr, "Try '%s --help' for more information.\n", prog);
            return 1;
        }
    }
    static char *dash[] = { "-" };
    char **files = cb_optind < argc ? argv + cb_optind : dash;
    int n = cb_optind < argc ? argc - cb_optind : 1;
    for (int i = 0; i < n; i++) {
        if (check) { rc |= check_file(files[i]); continue; }
        char hex[65];
        if (hash_file(files[i], hex) < 0) {
            cb_flush();
            fprintf(stderr, "%s: %s: %s\n", prog, files[i], strerror(errno));
            rc = 1;
            continue;
        }
        int esc = !o_zero && (strchr(files[i], '\\') || strchr(files[i], '\n') || strchr(files[i], '\r'));
        if (tag) {
            if (esc) cb_outc('\\');
            cb_printf("%s (", tag_name);
            if (esc) out_name(files[i]); else cb_outs(files[i]);
            cb_printf(") = %s", hex);
        } else {
            if (esc) cb_outc('\\');
            cb_outs(hex);
            cb_outs(binary ? " *" : "  ");
            if (esc) out_name(files[i]); else cb_outs(files[i]);
        }
        cb_outc(o_zero ? 0 : '\n');
    }
    if (cb_out_failed()) return 1;
    return rc;
}

int sha256sum_main(int argc, char **argv) { return sum_main(argc, argv, 0); }
int md5sum_main(int argc, char **argv) { return sum_main(argc, argv, 1); }
