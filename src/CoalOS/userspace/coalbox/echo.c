/* echo and printf. Linked into coalbox and into sh (builtins: a shell that starts a process for every echo spends
 * nearly all of a loop's time in fork and exec). */

#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/ctype.h>

int echo_main(int argc, char **argv);
int printf_main(int argc, char **argv);

/* --- echo --- */

static int unescape(const char *s) {
    for (; *s; s++) {
        if (*s != '\\' || !s[1]) { putchar(*s); continue; }
        switch (*++s) {
        case 'n': putchar('\n'); break;
        case 't': putchar('\t'); break;
        case 'r': putchar('\r'); break;
        case 'a': putchar('\a'); break;
        case 'b': putchar('\b'); break;
        case 'e': putchar(27); break;
        case 'c': return 1;
        case '0': {
            int v = 0, k = 0;
            while (k < 3 && s[1] >= '0' && s[1] <= '7') v = v * 8 + (*++s - '0'), k++;
            putchar(v);
            break;
        }
        default: putchar('\\'); putchar(*s); break;
        }
    }
    return 0;
}

int echo_main(int argc, char **argv) {
    int nl = 1, esc = 0, i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; i++) {
        const char *f = argv[i] + 1;
        while (*f == 'n' || *f == 'e' || *f == 'E') f++;
        if (*f) break;
        for (f = argv[i] + 1; *f; f++) {
            if (*f == 'n') nl = 0;
            else esc = *f == 'e';
        }
    }
    for (; i < argc; i++) {
        if (esc ? unescape(argv[i]) : fputs(argv[i], stdout) < 0) return 0;
        if (i + 1 < argc) putchar(' ');
    }
    if (nl) putchar('\n');
    return 0;
}

/* --- printf --- */

/* Decodes the escape after a backslash at *p (which points just past it) into *out; returns -1 for \c. */
static int pf_escape(const char **p) {
    int c = *(*p)++;
    switch (c) {
    case 'n': return '\n';
    case 't': return '\t';
    case 'r': return '\r';
    case 'a': return '\a';
    case 'b': return '\b';
    case 'f': return '\f';
    case 'v': return '\v';
    case 'c': return -1;
    case 'x': {
        int v = 0, k = 0;
        for (; k < 2 && isxdigit(**p); k++) v = v * 16 + (isdigit(**p) ? **p - '0' : (**p | 32) - 'a' + 10), (*p)++;
        return k ? v : 'x';
    }
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
        int v = c - '0';
        for (int k = 0; k < 2 && **p >= '0' && **p <= '7'; k++) v = v * 8 + *(*p)++ - '0';
        return v & 255;
    }
    }
    return c;
}

static int pf_number(const char *arg, long *out) {
    char *end;
    *out = 0;
    if (!arg) return 0;
    if ((arg[0] == '\'' || arg[0] == '"') && arg[1]) {          /* 'A is the code of A */
        *out = (unsigned char)arg[1];
        return 0;
    }
    *out = strtol(arg, &end, 0);
    if (end == arg || *end) {
        fprintf(stderr, "printf: '%s': expected a numeric value\n", arg);
        return 1;
    }
    return 0;
}

int printf_main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--")) argc--, argv++;      /* printf -- FORMAT, as in dash and bash */
    if (argc < 2) return fprintf(stderr, "printf: usage: printf FORMAT [ARGUMENT...]\n"), 1;
    int ai = 2, rc = 0, used;
    do {
        used = 0;
        for (const char *p = argv[1]; *p; p++) {
            if (*p == '\\') {
                p++;
                int c = pf_escape(&p);
                if (c < 0) return rc;
                putchar(c);
                p--;
                continue;
            }
            if (*p != '%') { putchar(*p); continue; }
            if (p[1] == '%') { putchar('%'); p++; continue; }
            char spec[24];
            int n = 0;
            spec[n++] = *p++;
            while (*p && strchr("-+ #0123456789.", *p) && n < 18) spec[n++] = *p++;
            const char *arg = ai < argc ? argv[ai] : NULL;
            char conv = *p;
            if (!conv || !strchr("diuxXocsb", conv)) {
                fprintf(stderr, "printf: %%%c: invalid conversion\n", conv ? conv : ' ');
                return 1;
            }
            ai += arg != NULL;
            used += arg != NULL;
            long v;
            if (conv == 's' || conv == 'c' || conv == 'b') {
                const char *s = arg ? arg : "";
                if (conv == 'b') {
                    for (; *s; s++) {
                        if (*s != '\\' || !s[1]) { putchar(*s); continue; }
                        s++;
                        int c = pf_escape(&s);
                        if (c < 0) return rc;
                        putchar(c);
                        s--;
                    }
                    continue;
                }
                spec[n++] = conv;
                spec[n] = 0;
                if (conv == 'c') printf(spec, *s);
                else printf(spec, s);
                continue;
            }
            rc |= pf_number(arg, &v);
            spec[n++] = 'l';
            spec[n++] = conv == 'i' ? 'd' : conv;
            spec[n] = 0;
            printf(spec, v);
        }
    } while (ai < argc && used);
    return rc;
}
