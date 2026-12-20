/* sed: the stream editor, GNU sed's behaviour for the scripts agents write.
 *
 *   sed [-nEsrz] [-i[SUFFIX]] [-e SCRIPT]... [-f FILE]... [SCRIPT] [FILE...]
 *
 * Addresses: N, $, /RE/ and \cREc (with I for case), first~step, addr1,addr2, addr1,+N, addr1,~N, 0,/RE/, and !.
 * Commands: { } s y p P d D n N q Q a i c = l r w h H g G x b t T : z F and #comments. a, i and c take GNU's
 * one-line form (`a text`) and the POSIX form (`a\` newline text). s flags: g p N i I w FILE; the replacement
 * knows & \1..\9 \n \t and the case escapes \U \L \u \l \E. Regular expressions: regex.c (basic; -E/-r extended).
 * -i edits each file in place through a temporary file in the same directory (renamed over it at the end).
 * Not supported (rejected with a message and status 1): the e command, s///e and s///m, and R/W.
 * Exit status: 0; 1 for a bad script or option; 2 when an input file cannot be read; 4 on an I/O error;
 * q/Q EXIT sets it. */

#include "cb.h"
#include "regex.h"

enum { A_NONE, A_LINE, A_LAST, A_RE, A_STEP, A_ZERO, A_PLUS, A_MULT };

struct addr { int type; long n, step; struct cb_re *re; };

struct cmd {
    struct addr a1, a2;
    int naddr, neg, in_range;
    long range_end;             /* for line-number and +N ends: the last line of the active range */
    char c;
    struct cb_re *re;           /* s */
    char *repl;                 /* s replacement, \ escapes kept */
    size_t repllen;
    int global, print, nth, eval;
    char *text;                 /* a i c: text; b t T :: label; r w: file name */
    size_t textlen;
    int jump;                   /* b t T: target command index (-1: end of script); {: index after the matching } */
    int wfile;                  /* w and s///w: index into wfiles */
    unsigned char ymap[256];
    int exit_code;
};

static struct cmd *cmds;
static int ncmds, capcmds;
static int o_quiet, o_ext, o_separate, o_inplace, o_null;
static const char *inplace_suffix;
static struct cb_re *last_re;
static int exit_status;

struct wf { char *name; int fd; };
static struct wf *wfiles;
static int nwfiles;

/* --- script parsing --- */

static const char *src, *src_end, *src_start;
static int expr_no;

static void die_script(const char *msg) {
    cb_flush();
    fprintf(stderr, "sed: -e expression #%d, char %d: %s\n", expr_no, (int)(src - src_start), msg);
    exit(1);
}

static void die(const char *msg, const char *arg) {
    cb_flush();
    if (arg) fprintf(stderr, "sed: %s%s\n", msg, arg);
    else fprintf(stderr, "sed: %s\n", msg);
    exit(1);
}

static struct cmd *new_cmd(void) {
    if (ncmds == capcmds) {
        capcmds = capcmds ? capcmds * 2 : 16;
        cmds = realloc(cmds, (size_t)capcmds * sizeof *cmds);
        if (!cmds) die("out of memory", NULL);
    }
    struct cmd *c = &cmds[ncmds++];
    memset(c, 0, sizeof *c);
    c->jump = -1;
    c->wfile = -1;
    return c;
}

static int peek(void) { return src < src_end ? (unsigned char)*src : -1; }
static void skip_blank(void) { while (src < src_end && (*src == ' ' || *src == '\t')) src++; }
static void skip_ws(void) { while (src < src_end && (isspace((unsigned char)*src) || *src == ';')) src++; }

/* Reads text up to an unescaped delimiter (regex or replacement). In a regex, "\n" becomes a newline and an escaped
 * delimiter becomes the delimiter itself (unless it is special: then it stays escaped). Returns a malloc'd copy. */
static char *delimited(int delim, size_t *len, int is_regex) {
    char *out = malloc((size_t)(src_end - src) + 1);
    size_t n = 0;
    if (!out) die("out of memory", NULL);
    int in_bracket = 0;
    for (;;) {
        if (src >= src_end) die_script(is_regex ? "unterminated address regex" : "unterminated `s' command");
        char ch = *src++;
        if (is_regex && in_bracket) {
            if (ch == ']' && in_bracket > 1) in_bracket = 0;
            else in_bracket++;
            out[n++] = ch;
            continue;
        }
        if (ch == '\\' && src < src_end) {
            char e = *src++;
            if (e == delim) {
                if (is_regex && delim != '/' && strchr(".*[]^$\\+?(){}|", delim)) out[n++] = '\\';
                out[n++] = e;
            } else if (e == '\n' && !is_regex) {
                out[n++] = '\\';
                out[n++] = '\n';
            } else {
                out[n++] = '\\';
                out[n++] = e;
            }
            continue;
        }
        if (ch == delim) break;
        if (is_regex && ch == '[') in_bracket = 1, n += 0;
        if (ch == '\n' && is_regex) die_script("unterminated address regex");
        out[n++] = ch;
    }
    out[n] = 0;
    *len = n;
    return out;
}

static struct cb_re *compile_re(const char *pat, size_t len, int icase) {
    if (!len) {
        if (!last_re) die("no previous regular expression", NULL);
        return NULL;                                /* NULL means: the last regex used */
    }
    char err[128];
    struct cb_re *re = cb_re_compile(pat, len, (o_ext ? RE_EXT : 0) | RE_SED | (icase ? RE_ICASE : 0), err, sizeof err);
    if (!re) die_script(err);
    last_re = re;
    return re;
}

static int parse_addr(struct addr *a) {
    int c = peek();
    if (isdigit(c)) {
        long n = 0;
        while (isdigit(peek())) n = n * 10 + (*src++ - '0');
        if (peek() == '~') {
            src++;
            long step = 0;
            while (isdigit(peek())) step = step * 10 + (*src++ - '0');
            a->type = A_STEP, a->n = n, a->step = step;
            return 1;
        }
        a->type = n == 0 ? A_ZERO : A_LINE;
        a->n = n;
        return 1;
    }
    if (c == '$') { src++; a->type = A_LAST; return 1; }
    if (c == '/' || c == '\\') {
        int delim = '/';
        src++;
        if (c == '\\') {
            if (src >= src_end) die_script("unexpected end");
            delim = *src++;
        }
        size_t len;
        char *pat = delimited(delim, &len, 1);
        int icase = 0;
        while (peek() == 'I' || peek() == 'M') {
            if (peek() == 'M') die_script("the M address flag is not supported");
            icase = 1;
            src++;
        }
        a->type = A_RE;
        a->re = compile_re(pat, len, icase);
        free(pat);
        return 1;
    }
    return 0;
}

/* Text for a, i, c: GNU one-liner (`a text`) or POSIX (`a\` newline text, lines continued with a backslash). */
static void parse_text(struct cmd *cmd) {
    skip_blank();
    if (peek() == '\\') {
        src++;
        skip_blank();
        if (peek() == '\n') src++;
    }
    char *out = malloc((size_t)(src_end - src) + 2);
    size_t n = 0;
    if (!out) die("out of memory", NULL);
    while (src < src_end && *src != '\n') {
        if (*src == '\\' && src + 1 < src_end) {
            src++;
            if (*src == '\n') { out[n++] = '\n'; src++; continue; }
            if (*src == 't') { out[n++] = '\t'; src++; continue; }
            out[n++] = *src++;
            continue;
        }
        out[n++] = *src++;
    }
    out[n++] = '\n';
    out[n] = 0;
    cmd->text = out;
    cmd->textlen = n;
}

static char *parse_word(void) {             /* a label or file name: up to newline (and ; for labels) */
    skip_blank();
    const char *s = src;
    while (src < src_end && *src != '\n' && *src != ';') src++;
    const char *e = src;
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
    char *w = malloc((size_t)(e - s) + 1);
    if (!w) die("out of memory", NULL);
    memcpy(w, s, (size_t)(e - s));
    w[e - s] = 0;
    return w;
}

static char *parse_filename(void) {
    skip_blank();
    const char *s = src;
    while (src < src_end && *src != '\n') src++;
    char *w = malloc((size_t)(src - s) + 1);
    if (!w) die("out of memory", NULL);
    memcpy(w, s, (size_t)(src - s));
    w[src - s] = 0;
    return w;
}

static int open_wfile(const char *name) {
    for (int i = 0; i < nwfiles; i++)
        if (!strcmp(wfiles[i].name, name)) return i;
    wfiles = realloc(wfiles, (size_t)(nwfiles + 1) * sizeof *wfiles);
    if (!wfiles) die("out of memory", NULL);
    int fd = !strcmp(name, "/dev/stdout") ? 1 : !strcmp(name, "/dev/stderr") ? 2 : open(name, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd < 0) {
        cb_flush();
        fprintf(stderr, "sed: couldn't open file %s: %s\n", name, strerror(errno));
        exit(4);
    }
    wfiles[nwfiles].name = strdup(name);
    wfiles[nwfiles].fd = fd;
    return nwfiles++;
}

static void end_of_cmd(void) {
    skip_blank();
    int c = peek();
    if (c == -1 || c == ';' || c == '\n' || c == '}' || c == '#') {
        if (c == ';' || c == '\n') src++;
        return;
    }
    die_script("extra characters after command");
}

static void parse_script(const char *script, size_t len) {
    int stack[256], sp = 0;
    src = src_start = script;
    src_end = script + len;
    for (;;) {
        skip_ws();
        if (src >= src_end) break;
        if (*src == '#') {
            while (src < src_end && *src != '\n') src++;
            continue;
        }
        struct cmd *cmd = new_cmd();
        if (parse_addr(&cmd->a1)) {
            cmd->naddr = 1;
            skip_blank();
            if (peek() == ',') {
                src++;
                skip_blank();
                if (peek() == '+' || peek() == '~') {
                    int t = *src++ == '+' ? A_PLUS : A_MULT;
                    long n = 0;
                    if (!isdigit(peek())) die_script("expected address");
                    while (isdigit(peek())) n = n * 10 + (*src++ - '0');
                    cmd->a2.type = t, cmd->a2.n = n;
                } else if (!parse_addr(&cmd->a2)) {
                    die_script("unexpected `,'");
                }
                if (cmd->a2.type == A_ZERO) die_script("invalid usage of line address 0");
                cmd->naddr = 2;
            }
            if (cmd->a1.type == A_ZERO && !(cmd->naddr == 2 && cmd->a2.type == A_RE)) die_script("invalid usage of line address 0");
        }
        skip_blank();
        while (peek() == '!') { cmd->neg = 1; src++; skip_blank(); }
        if (src >= src_end) die_script("missing command");
        char c = *src++;
        cmd->c = c;
        switch (c) {
        case '{':
            if (sp == 256) die_script("too many {");
            stack[sp++] = ncmds - 1;
            continue;
        case '}':
            if (!sp) die_script("unexpected `}'");
            if (cmd->naddr) die_script("} doesn't want any addresses");
            cmds[stack[--sp]].jump = ncmds;     /* { jumps past its } when its address does not match */
            end_of_cmd();
            continue;
        case '=': case 'd': case 'D': case 'g': case 'G': case 'h': case 'H': case 'l': case 'n': case 'N':
        case 'p': case 'P': case 'x': case 'z': case 'F':
            end_of_cmd();
            continue;
        case 'q': case 'Q':
            if (cmd->naddr == 2) die_script("command only uses one address");
            skip_blank();
            while (isdigit(peek())) cmd->exit_code = cmd->exit_code * 10 + (*src++ - '0');
            end_of_cmd();
            continue;
        case 'a': case 'i': case 'c':
            parse_text(cmd);
            continue;
        case ':':
            if (cmd->naddr) die_script(": doesn't want any addresses");
            cmd->text = parse_word();
            if (!*cmd->text) die_script("\":\" lacks a label");
            if (peek() == ';') src++;
            continue;
        case 'b': case 't': case 'T':
            cmd->text = parse_word();
            if (peek() == ';') src++;
            continue;
        case 'r':
            cmd->text = parse_filename();
            continue;
        case 'w':
            cmd->text = parse_filename();
            cmd->wfile = open_wfile(cmd->text);
            continue;
        case 'y': {
            if (src >= src_end) die_script("unterminated `y' command");
            int delim = *src++;
            size_t l1, l2;
            char *a = delimited(delim, &l1, 0), *b = delimited(delim, &l2, 0);
            unsigned char from[512], to[512];
            size_t n1 = 0, n2 = 0;
            for (size_t i = 0; i < l1; i++) from[n1++] = a[i] == '\\' && i + 1 < l1 ? (a[++i] == 'n' ? '\n' : a[i] == 't' ? '\t' : a[i]) : a[i];
            for (size_t i = 0; i < l2; i++) to[n2++] = b[i] == '\\' && i + 1 < l2 ? (b[++i] == 'n' ? '\n' : b[i] == 't' ? '\t' : b[i]) : b[i];
            free(a);
            free(b);
            if (n1 != n2) die_script("strings for `y' command are different lengths");
            for (int k = 0; k < 256; k++) cmd->ymap[k] = (unsigned char)k;
            for (size_t k = 0; k < n1; k++) cmd->ymap[from[k]] = to[k];
            end_of_cmd();
            continue;
        }
        case 's': {
            if (src >= src_end) die_script("unterminated `s' command");
            int delim = *src++;
            if (delim == '\n' || delim == '\\') die_script("unterminated `s' command");
            size_t plen;
            char *pat = delimited(delim, &plen, 1);
            cmd->repl = delimited(delim, &cmd->repllen, 0);
            int icase = 0;
            for (;;) {
                int f = peek();
                if (f == 'g') cmd->global = 1, src++;
                else if (f == 'p') cmd->print = 1, src++;
                else if (f == 'i' || f == 'I') icase = 1, src++;
                else if (isdigit(f)) {
                    long n = 0;
                    while (isdigit(peek())) n = n * 10 + (*src++ - '0');
                    if (!n) die_script("number option to `s' command may not be zero");
                    cmd->nth = (int)n;
                } else if (f == 'w') {
                    src++;
                    cmd->text = parse_filename();
                    cmd->wfile = open_wfile(cmd->text);
                    break;
                } else if (f == 'e' || f == 'm' || f == 'M') {
                    die_script("this s command flag is not supported (e, m)");
                } else break;
            }
            cmd->re = compile_re(pat, plen, icase);
            free(pat);
            /* check group references against the regex */
            int nsub = cb_re_nsub(cmd->re ? cmd->re : last_re);
            for (size_t k = 0; k + 1 < cmd->repllen; k++) {
                if (cmd->repl[k] != '\\') continue;
                k++;
                if (cmd->repl[k] >= '1' && cmd->repl[k] <= '9' && cmd->repl[k] - '0' > nsub)
                    die_script("invalid reference \\1 on `s' command's RHS");
            }
            if (cmd->wfile < 0) end_of_cmd();
            continue;
        }
        case 'e': case 'R': case 'W': case 'v':
            if (c == 'v') { parse_word(); if (peek() == ';') src++; continue; }
            die_script("this command is not supported here (e, R, W)");
            /* fallthrough */
        default: {
            char msg[64];
            snprintf(msg, sizeof msg, "unknown command: `%c'", c);
            die_script(msg);
        }
        }
    }
    if (sp) {
        src = src_end;
        die_script("unmatched `{'");
    }
}

static void resolve_labels(void) {
    for (int i = 0; i < ncmds; i++) {
        struct cmd *c = &cmds[i];
        if (c->c != 'b' && c->c != 't' && c->c != 'T') continue;
        if (!*c->text) { c->jump = ncmds; continue; }
        c->jump = -2;
        for (int j = 0; j < ncmds; j++)
            if (cmds[j].c == ':' && !strcmp(cmds[j].text, c->text)) c->jump = j;
        if (c->jump == -2) die("can't find label for jump to `", c->text), exit(1);
    }
}

/* --- buffers and output --- */

struct buf { char *s; size_t n, cap; };

static void buf_reserve(struct buf *b, size_t n) {
    if (n <= b->cap) return;
    size_t cap = b->cap ? b->cap : 128;
    while (cap < n) cap *= 2;
    char *s = realloc(b->s, cap);
    if (!s) die("out of memory", NULL);
    b->s = s;
    b->cap = cap;
}

static void buf_set(struct buf *b, const char *s, size_t n) { buf_reserve(b, n + 1); memmove(b->s, s, n); b->n = n; }
static void buf_add(struct buf *b, const char *s, size_t n) { buf_reserve(b, b->n + n + 1); memcpy(b->s + b->n, s, n); b->n += n; }
static void buf_addc(struct buf *b, char c) { buf_reserve(b, b->n + 2); b->s[b->n++] = c; }

static int out_fd = 1;                      /* 1, or the temporary file of -i */
static struct buf outb;
static int missing_nl;                      /* the last write was a line without its newline */
static char eolc = '\n';

static void out_flush(void) {
    if (out_fd == 1) { cb_out(outb.s, outb.n); }
    else if (outb.n && cb_write_all(out_fd, outb.s, outb.n) < 0) {
        cb_flush();
        fprintf(stderr, "sed: couldn't write: %s\n", strerror(errno));
        exit(4);
    }
    outb.n = 0;
}

static void out_raw(const char *s, size_t n) {
    if (missing_nl) { buf_addc(&outb, eolc); missing_nl = 0; }
    buf_add(&outb, s, n);
    if (outb.n > 32768) out_flush();
}

static int line_had_nl;                     /* the current input line ended with a newline */

/* Writes a line of the pattern space; the newline is left off only for a last line that had none. */
static void out_line(const char *s, size_t n) {
    out_raw(s, n);
    if (line_had_nl) buf_addc(&outb, eolc);
    else missing_nl = 1;
}

static void write_wfile(int k, const char *s, size_t n) {
    if (wfiles[k].fd == 1) { out_line(s, n); return; }
    if (cb_write_all(wfiles[k].fd, s, n) < 0 || cb_write_all(wfiles[k].fd, &eolc, 1) < 0) {
        fprintf(stderr, "sed: couldn't write to %s: %s\n", wfiles[k].name, strerror(errno));
        exit(4);
    }
}

/* --- input --- */

static char **inputs;
static int ninputs, cur_input = -1;
static struct cb_lr reader;
static int reader_open;
static const char *cur_name = "-";
static long lineno;
static struct buf look;                     /* the next line, read ahead to know whether this one is the last */
static int have_look, look_nl, look_starts_file;
static int file_changed;                    /* -i/-s: the line just read starts a new file */

static void inplace_finish(void);
static void inplace_start(const char *name);

static int open_next_input(void) {
    while (++cur_input < ninputs) {
        const char *name = inputs[cur_input];
        if (cb_lr_open(&reader, name) < 0) {
            cb_flush();
            fprintf(stderr, "sed: can't read %s: %s\n", name, strerror(errno));
            exit_status = 2;
            continue;
        }
        struct stat st;
        if (fstat(reader.fd, &st) == 0 && S_ISDIR(st.st_mode)) {
            cb_flush();
            fprintf(stderr, "sed: couldn't edit %s: not a regular file\n", name);
            cb_lr_close(&reader);
            exit_status = o_inplace ? 4 : 2;
            continue;
        }
        reader.sep = eolc;
        reader_open = 1;
        return 1;
    }
    return 0;
}

/* Reads one line into b. Returns 0 at the end of all input. */
static int raw_read(struct buf *b, int *nl, int *starts_file) {
    *starts_file = 0;
    for (;;) {
        if (!reader_open) {
            if (!open_next_input()) return 0;
            *starts_file = 1;
        }
        size_t len;
        char *s = cb_lr_next(&reader, &len, nl);
        if (s) {
            buf_set(b, s, len);
            return 1;
        }
        if (reader.err) {
            cb_flush();
            fprintf(stderr, "sed: read error on %s: %s\n", inputs[cur_input], strerror(reader.err));
            exit_status = 2;
        }
        cb_lr_close(&reader);
        reader_open = 0;
    }
}

static int input_index_of_look;

/* The next input line into ps. Returns 0 at the end of input. */
static int read_line(struct buf *ps) {
    if (!have_look) {
        int sf;
        if (!raw_read(&look, &look_nl, &sf)) return 0;
        look_starts_file = sf;
        input_index_of_look = cur_input;
        have_look = 1;
    }
    file_changed = look_starts_file;
    int idx = input_index_of_look;
    buf_set(ps, look.s, look.n);
    line_had_nl = look_nl;
    have_look = 0;
    if (file_changed && (o_inplace || o_separate)) lineno = 0;
    if (file_changed && o_inplace) {
        inplace_finish();
        inplace_start(inputs[idx]);
    }
    cur_name = inputs[idx];
    lineno++;
    return 1;
}

static int is_last_line(void) {
    if (!have_look) {
        int sf;
        if (raw_read(&look, &look_nl, &sf)) {
            have_look = 1;
            look_starts_file = sf;
            input_index_of_look = cur_input;
        }
    }
    if (!have_look) return 1;
    return (o_inplace || o_separate) && look_starts_file;
}

/* --- -i --- */

static char *tmp_name, *target_name;

static void inplace_start(const char *name) {
    out_flush();
    size_t n = strlen(name);
    tmp_name = malloc(n + 16);
    if (!tmp_name) die("out of memory", NULL);
    const char *slash = strrchr(name, '/');
    size_t dl = slash ? (size_t)(slash - name) + 1 : 0;
    memcpy(tmp_name, name, dl);
    snprintf(tmp_name + dl, n + 16 - dl, "sed%dXXX", (int)getpid());
    struct stat st;
    mode_t mode = stat(name, &st) == 0 ? (mode_t)(st.st_mode & 07777) : 0644;
    out_fd = open(tmp_name, O_WRONLY | O_CREAT | O_TRUNC, mode);
    if (out_fd < 0) {
        cb_flush();
        fprintf(stderr, "sed: couldn't open temporary file %s: %s\n", tmp_name, strerror(errno));
        exit(4);
    }
    target_name = strdup(name);
}

static void inplace_finish(void) {
    if (!target_name) return;
    out_flush();
    missing_nl = 0;
    close(out_fd);
    out_fd = 1;
    if (inplace_suffix && *inplace_suffix) {
        char *bak;
        const char *star = strchr(inplace_suffix, '*');
        if (star) {                                 /* GNU: * in the suffix stands for the file's base name */
            const char *base = cb_base(target_name);
            size_t dl = (size_t)(base - target_name);
            bak = malloc(strlen(target_name) + strlen(inplace_suffix) * (strlen(base) + 1) + 2);
            if (!bak) die("out of memory", NULL);
            size_t k = 0;
            if (!strchr(inplace_suffix, '/')) memcpy(bak, target_name, dl), k = dl;
            for (const char *p = inplace_suffix; *p; p++) {
                if (*p == '*') { strcpy(bak + k, base); k += strlen(base); }
                else bak[k++] = *p;
            }
            bak[k] = 0;
        } else {
            bak = malloc(strlen(target_name) + strlen(inplace_suffix) + 1);
            if (!bak) die("out of memory", NULL);
            strcpy(bak, target_name);
            strcat(bak, inplace_suffix);
        }
        if (rename(target_name, bak) < 0) {
            fprintf(stderr, "sed: cannot rename %s: %s\n", target_name, strerror(errno));
            exit(4);
        }
        free(bak);
    }
    if (rename(tmp_name, target_name) < 0) {
        fprintf(stderr, "sed: cannot rename %s: %s\n", tmp_name, strerror(errno));
        exit(4);
    }
    free(tmp_name);
    free(target_name);
    tmp_name = target_name = NULL;
}

/* --- execution --- */

static struct buf ps, hs, appendq;          /* pattern space, hold space, text to print at the end of the cycle */
static int quit_now, replaced;

static int match_re(struct cb_re *re, const char *s, size_t n) {
    struct cb_re *r = re ? re : last_re;
    if (re) last_re = re;
    return cb_re_exec(r, s, n, 0, 0, NULL, 0) == 1;
}

static int match_addr(struct addr *a) {
    switch (a->type) {
    case A_LINE: return lineno == a->n;
    case A_LAST: return is_last_line();
    case A_RE: return match_re(a->re, ps.s, ps.n);
    case A_STEP: return a->step <= 0 ? lineno == a->n : lineno >= a->n && (lineno - a->n) % a->step == 0;
    case A_ZERO: return 0;
    }
    return 0;
}

static int match_start(struct cmd *c);

static int selected(struct cmd *c) {
    if (!c->naddr) return 1;
    if (c->naddr == 1) return match_addr(&c->a1);
    if (c->in_range) {
        int end = 0;
        switch (c->a2.type) {
        case A_LINE: case A_PLUS:
            if (lineno >= c->range_end) end = 1;
            if (lineno > c->range_end) { c->in_range = 0; return match_start(c); }
            break;
        case A_MULT:
            end = c->a2.n <= 0 || lineno % c->a2.n == 0;
            break;
        default:
            end = match_addr(&c->a2);
        }
        if (end) c->in_range = 0;
        return 1;
    }
    return match_start(c);
}

static int match_start(struct cmd *c) {
    int start = c->a1.type == A_ZERO ? lineno == 1 :          /* 0,/re/ starts on line 1 only */ match_addr(&c->a1);
    if (!start) return 0;
    switch (c->a2.type) {
    case A_LINE:
        if (c->a2.n > lineno) { c->in_range = 1; c->range_end = c->a2.n; }
        break;
    case A_PLUS:
        if (c->a2.n > 0) { c->in_range = 1; c->range_end = lineno + c->a2.n; }
        break;
    case A_MULT:
        if (c->a2.n > 0 && lineno % c->a2.n != 0) c->in_range = 1;
        break;
    case A_LAST:
        if (!is_last_line()) c->in_range = 1;
        break;
    case A_RE:
        if (c->a1.type == A_ZERO && match_addr(&c->a2)) break;     /* 0,/re/: the first line can end it */
        c->in_range = 1;
        break;
    default:
        c->in_range = 1;
    }
    return 1;
}

static void append_case(struct buf *b, const char *s, size_t n, int *mode, int *once) {
    for (size_t i = 0; i < n; i++) {
        int ch = (unsigned char)s[i];
        if (*once == 1) ch = toupper(ch), *once = 0;
        else if (*once == 2) ch = tolower(ch), *once = 0;
        else if (*mode == 1) ch = toupper(ch);
        else if (*mode == 2) ch = tolower(ch);
        buf_addc(b, (char)ch);
    }
}

static int do_subst(struct cmd *c) {
    struct cb_re *re = c->re ? c->re : last_re;
    if (c->re) last_re = c->re;
    int nsub = cb_re_nsub(re);
    if (nsub > 9) nsub = 9;
    size_t m[20];
    struct buf out = { 0 };
    size_t pos = 0, copied = 0, prev_end = (size_t)-1;
    int count = 0, did = 0, eflags = 0;
    while (pos <= ps.n) {
        int r = cb_re_exec(re, ps.s, ps.n, pos, eflags, m, nsub + 1);
        if (r < 0) die("out of memory", NULL);
        if (r == 0) break;
        if (m[0] == m[1] && m[0] == prev_end) {     /* no empty match right after a match (GNU) */
            if (m[1] >= ps.n) break;
            pos = m[1] + 1;
            continue;
        }
        prev_end = m[1];
        count++;
        if (!c->nth || count >= c->nth) {
            buf_add(&out, ps.s + copied, m[0] - copied);
            int mode = 0, once = 0;
            for (size_t k = 0; k < c->repllen; k++) {
                char ch = c->repl[k];
                if (ch == '&') { append_case(&out, ps.s + m[0], m[1] - m[0], &mode, &once); continue; }
                if (ch == '\\' && k + 1 < c->repllen) {
                    char e = c->repl[++k];
                    if (e >= '1' && e <= '9') {
                        int g = e - '0';
                        if (m[2 * g] != (size_t)-1) append_case(&out, ps.s + m[2 * g], m[2 * g + 1] - m[2 * g], &mode, &once);
                        continue;
                    }
                    switch (e) {
                    case 'n': buf_addc(&out, '\n'); continue;
                    case 't': buf_addc(&out, '\t'); continue;
                    case '\n': buf_addc(&out, '\n'); continue;
                    case 'U': mode = 1; once = 0; continue;
                    case 'L': mode = 2; once = 0; continue;
                    case 'E': mode = 0; once = 0; continue;
                    case 'u': once = 1; continue;
                    case 'l': once = 2; continue;
                    }
                    append_case(&out, &e, 1, &mode, &once);
                    continue;
                }
                append_case(&out, &ch, 1, &mode, &once);
            }
            copied = m[1];
            did = 1;
            if (!c->global) break;
        }
        if (m[1] == m[0]) {                         /* empty match: step over one character */
            if (m[1] >= ps.n) break;
            pos = m[1] + 1;
        } else {
            pos = m[1];
        }
        eflags = RE_NOTBOL;
        (void)eflags;
    }
    if (!did) { free(out.s); return 0; }
    buf_add(&out, ps.s + copied, ps.n - copied);
    free(ps.s);
    ps = out;
    return 1;
}

static void list_line(void) {                   /* l: unambiguous form, wrapped at 70 columns as GNU */
    struct buf b = { 0 };
    int col = 0;
    for (size_t i = 0; i < ps.n; i++) {
        unsigned char ch = (unsigned char)ps.s[i];
        char tmp[8];
        const char *esc = NULL;
        switch (ch) {
        case '\\': esc = "\\\\"; break;
        case '\a': esc = "\\a"; break;
        case '\b': esc = "\\b"; break;
        case '\f': esc = "\\f"; break;
        case '\n': esc = "\\n"; break;
        case '\r': esc = "\\r"; break;
        case '\t': esc = "\\t"; break;
        case '\v': esc = "\\v"; break;
        }
        if (!esc && !isprint(ch)) { snprintf(tmp, sizeof tmp, "\\%03o", ch); esc = tmp; }
        size_t w = esc ? strlen(esc) : 1;
        if (col + (int)w > 69) { buf_add(&b, "\\\n", 2); col = 0; }
        if (esc) buf_add(&b, esc, w);
        else buf_addc(&b, (char)ch);
        col += (int)w;
    }
    buf_add(&b, "$\n", 2);
    out_raw(b.s, b.n);
    free(b.s);
}

static void flush_append(void) {
    if (appendq.n) { out_raw(appendq.s, appendq.n); appendq.n = 0; }
}

static void queue_file(const char *name) {
    size_t n;
    char *t = cb_read_all(name, &n);
    if (!t) return;                             /* r: a missing file is silently ignored */
    if (n) {
        buf_add(&appendq, t, n);
        if (t[n - 1] != '\n') buf_addc(&appendq, '\n');
    }
    free(t);
}

static void end_cycle(int autoprint) {
    if (autoprint && !o_quiet) out_line(ps.s, ps.n);
    flush_append();
}

/* Runs the script on the pattern space. Returns 0 at the end of the cycle, 1 to restart it without reading (D). */
static int run(void) {
    for (int pc = 0; pc < ncmds && !quit_now;) {
        struct cmd *c = &cmds[pc];
        if (c->c == '}' || c->c == ':') { pc++; continue; }
        int sel = selected(c) != c->neg;
        if (!sel) {
            pc = c->c == '{' ? c->jump : pc + 1;
            continue;
        }
        switch (c->c) {
        case '{': break;
        case '=': { char b[24]; int n = snprintf(b, sizeof b, "%ld\n", lineno); out_raw(b, (size_t)n); break; }
        case 'a': buf_add(&appendq, c->text, c->textlen); break;
        case 'i': out_raw(c->text, c->textlen); break;
        case 'c':
            if (!c->naddr || c->naddr == 1 || !c->in_range || c->neg) out_raw(c->text, c->textlen);
            end_cycle(0);
            return 0;
        case 'd': end_cycle(0); return 0;
        case 'D': {
            char *nl = cb_memchr(ps.s, '\n', ps.n);
            if (!nl) { end_cycle(0); return 0; }
            size_t k = (size_t)(nl - ps.s) + 1;
            memmove(ps.s, ps.s + k, ps.n - k);
            ps.n -= k;
            flush_append();
            return 1;
        }
        case 'p': out_line(ps.s, ps.n); break;
        case 'P': {
            char *nl = cb_memchr(ps.s, '\n', ps.n);
            size_t k = nl ? (size_t)(nl - ps.s) : ps.n;
            out_raw(ps.s, k);
            buf_addc(&outb, eolc);
            break;
        }
        case 'l': list_line(); break;
        case 'n':
            if (is_last_line()) {                   /* GNU: no next line ends the script; autoprint still happens */
                if (!o_quiet) out_line(ps.s, ps.n);
                flush_append();
                if (!have_look) quit_now = 1;
                return 0;
            }
            if (!o_quiet) out_line(ps.s, ps.n);
            flush_append();
            read_line(&ps);
            break;
        case 'N':
            if (is_last_line()) {                   /* GNU: no next line prints the pattern space and stops */
                if (!o_quiet) out_line(ps.s, ps.n);
                flush_append();
                if (!have_look) quit_now = 1;
                return 0;
            }
            flush_append();
            {
                struct buf tmp = { 0 };
                buf_set(&tmp, ps.s, ps.n);
                read_line(&ps);
                buf_addc(&tmp, '\n');
                buf_add(&tmp, ps.s, ps.n);
                free(ps.s);
                ps = tmp;
            }
            break;
        case 'q': end_cycle(1); quit_now = 1; exit_status = c->exit_code ? c->exit_code : exit_status; return 0;
        case 'Q': quit_now = 1; exit_status = c->exit_code ? c->exit_code : exit_status; return 0;
        case 'r': queue_file(c->text); break;
        case 'w': write_wfile(c->wfile, ps.s, ps.n); break;
        case 'h': buf_set(&hs, ps.s, ps.n); break;
        case 'H': buf_addc(&hs, '\n'); buf_add(&hs, ps.s, ps.n); break;
        case 'g': buf_set(&ps, hs.s ? hs.s : "", hs.n); break;
        case 'G': buf_addc(&ps, '\n'); buf_add(&ps, hs.s ? hs.s : "", hs.n); break;
        case 'x': { struct buf t = ps; ps = hs; hs = t; if (!ps.s) buf_reserve(&ps, 1); break; }
        case 'z': ps.n = 0; break;
        case 'F': out_raw(cur_name, strlen(cur_name)); out_raw("\n", 1); break;
        case 'y': for (size_t k = 0; k < ps.n; k++) ps.s[k] = (char)c->ymap[(unsigned char)ps.s[k]]; break;
        case 's':
            if (do_subst(c)) {
                replaced = 1;
                if (c->print) out_line(ps.s, ps.n);
                if (c->wfile >= 0) write_wfile(c->wfile, ps.s, ps.n);
            }
            break;
        case 'b': pc = c->jump; continue;
        case 't': if (replaced) { replaced = 0; pc = c->jump; continue; } break;
        case 'T': if (!replaced) { pc = c->jump; continue; } replaced = 0; break;
        }
        pc++;
    }
    end_cycle(1);
    return 0;
}

static const struct cb_longopt longs[] = {
    { "quiet", 0, 'n' }, { "silent", 0, 'n' }, { "expression", 1, 'e' }, { "file", 1, 'f' },
    { "in-place", 2, 'I' }, { "regexp-extended", 0, 'E' }, { "separate", 0, 's' }, { "null-data", 0, 'z' },
    { "posix", 0, 'P' }, { "unbuffered", 0, 'u' }, { "sandbox", 0, 'S' }, { NULL, 0, 0 },
};

static struct buf script;
static int nscripts;

static void add_script(const char *s, size_t n) {
    if (nscripts++) buf_addc(&script, '\n');
    buf_add(&script, s, n);
}

int sed_main(int argc, char **argv) {
    int c;
    cb_optind = 0;
    /* -i takes an optional suffix glued to it (-i.bak); getopt cannot express that, so -i is handled here */
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--")) break;
        if (argv[i][0] == '-' && argv[i][1] == 'i') {
            o_inplace = 1;
            inplace_suffix = argv[i][2] ? argv[i] + 2 : NULL;
            argv[i] = "--sandbox";                  /* a no-op option in its place */
        } else if (argv[i][0] == '-' && argv[i][1] != '-' && strchr(argv[i], 'i') && !strpbrk(argv[i], "ef")) {
            /* -ni, -Ei: i ends a cluster, the rest is its suffix */
            char *p = strchr(argv[i], 'i');
            o_inplace = 1;
            inplace_suffix = p[1] ? p + 1 : NULL;
            *p = 0;
        }
    }
    while ((c = cb_getopt(argc, argv, "ne:f:Ersz", longs)) != -1) {
        switch (c) {
        case 'n': o_quiet = 1; break;
        case 'e': add_script(cb_optarg, strlen(cb_optarg)); break;
        case 'f': {
            size_t n;
            char *t = cb_read_all(cb_optarg, &n);
            if (!t) { fprintf(stderr, "sed: couldn't open file %s: %s\n", cb_optarg, strerror(errno)); return 1; }
            if (n && t[n - 1] == '\n') n--;
            add_script(t, n);
            free(t);
            break;
        }
        case 'E': case 'r': o_ext = 1; break;
        case 's': o_separate = 1; break;
        case 'z': o_null = 1; eolc = 0; break;
        case 'I': o_inplace = 1; inplace_suffix = cb_optarg; break;
        case 'P': case 'u': case 'S': break;
        default:
            fputs("Usage: sed [OPTION]... {script-only-if-no-other-script} [input-file]...\n", stderr);
            return 1;
        }
    }
    if (!nscripts) {
        if (cb_optind >= argc) {
            fputs("Usage: sed [OPTION]... {script-only-if-no-other-script} [input-file]...\n", stderr);
            return 1;
        }
        add_script(argv[cb_optind], strlen(argv[cb_optind]));
        cb_optind++;
    }
    expr_no = 1;
    parse_script(script.s ? script.s : "", script.n);
    resolve_labels();
    static char *stdin_only[] = { "-" };
    inputs = cb_optind < argc ? argv + cb_optind : stdin_only;
    ninputs = cb_optind < argc ? argc - cb_optind : 1;
    if (o_inplace && cb_optind >= argc) die("no input files", NULL);
    buf_reserve(&ps, 1);
    while (!quit_now) {
        if (!read_line(&ps)) break;
        while (run() == 1 && !quit_now) {}
    }
    out_flush();
    if (o_inplace) {
        inplace_finish();
        /* files after a q are left as they were; files never reached (all empty) still exist */
    }
    for (int i = 0; i < nwfiles; i++) if (wfiles[i].fd > 2) close(wfiles[i].fd);
    if (cb_out_failed()) return 4;
    return exit_status;
}
