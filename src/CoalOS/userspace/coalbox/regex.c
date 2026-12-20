/* Regular expressions for grep, sed and find: POSIX basic and extended syntax with the GNU extensions agents use.
 *
 * Syntax. Both: . [...] (ranges, negation, [:class:], [=c=], [.c.]) ^ $ * and the escapes \w \W \s \S \b \B \< \>
 * \` \'. Extended (-E): | ( ) + ? {m,n}. Basic: \( \) \{m,n\} and GNU's \| \+ \?; ^ and $ are anchors only at the
 * ends of the expression or of a group or alternative, and * is literal where it cannot repeat anything.
 * Not supported, rejected at compile time with a message: back-references in a pattern (\1..\9).
 *
 * Matching: a Pike VM (Thompson NFA with capture slots), so time is linear in the text and nothing backtracks.
 * The match reported is the leftmost, and among those the longest, as POSIX asks; group boundaries come from the
 * highest-priority thread that reaches that longest end, which agrees with GNU in the cases agents write.
 * Text is explicit-length and binary safe. */

#include "cb.h"
#include "regex.h"

enum { N_CHAR, N_ANY, N_CLASS, N_ASSERT, N_CAT, N_ALT, N_GROUP, N_REP, N_EMPTY };
enum { A_BOL, A_EOL, A_WORDB, A_NWORDB, A_WBEG, A_WEND, A_NOTWORD_BEFORE, A_NOTWORD_AFTER };
enum { I_CHAR, I_ANY, I_CLASS, I_SPLIT, I_JMP, I_SAVE, I_ASSERT, I_MATCH };

struct node {
    int type, c, min, max, group;           /* c: char, assertion kind or class index */
    struct node *a, *b;                     /* CAT/ALT: a then b; GROUP/REP: a */
};

struct inst { unsigned char op; int x, y; };

struct cb_re {
    struct inst *prog;
    int plen, ngroups, flags, can_empty, anchored;
    unsigned char (*classes)[32];
    int nclasses;
    unsigned char first[32];                /* bytes that can start a match (when !can_empty) */
    int use_first;
    char *must;                             /* a literal every match contains (folded with RE_ICASE) */
    size_t mustlen;
    int literal;                            /* the whole pattern is the literal `must` */
    int *ibuf;                              /* matcher scratch, kept between calls */
    size_t *cbuf, cbuf_len;
};

/* --- parser --- */

struct parser {
    const char *p, *end;
    int flags, ngroups, err;
    char *errbuf;
    size_t errlen;
    unsigned char (*classes)[32];
    int nclasses, capclasses;
    struct node *pool;
    int npool, cappool;
};

static void perr(struct parser *ps, const char *msg) {
    if (!ps->err) snprintf(ps->errbuf, ps->errlen, "%s", msg);
    ps->err = 1;
}

static struct node *mk(struct parser *ps, int type) {
    struct node *n = calloc(1, sizeof *n);
    if (!n) { perr(ps, "out of memory"); return NULL; }
    n->type = type;
    return n;
}

static void free_node(struct node *n) {
    if (!n) return;
    free_node(n->a);
    free_node(n->b);
    free(n);
}

static int new_class(struct parser *ps) {
    if (ps->nclasses == ps->capclasses) {
        ps->capclasses = ps->capclasses ? ps->capclasses * 2 : 8;
        void *nc = realloc(ps->classes, (size_t)ps->capclasses * 32);
        if (!nc) { perr(ps, "out of memory"); return -1; }
        ps->classes = nc;
    }
    memset(ps->classes[ps->nclasses], 0, 32);
    return ps->nclasses++;
}

#define SETBIT(cls, ch) ((cls)[(unsigned char)(ch) >> 3] |= (unsigned char)(1u << ((unsigned char)(ch) & 7)))
#define HASBIT(cls, ch) ((cls)[(unsigned char)(ch) >> 3] & (1u << ((unsigned char)(ch) & 7)))

static int is_word(int c) { return isalnum(c) || c == '_'; }

static int named_class(const char *name, size_t n, int c) {
    static const struct { const char *name; int (*is)(int); } cls[] = {
        { "upper", isupper }, { "lower", islower }, { "digit", isdigit }, { "alpha", isalpha }, { "alnum", isalnum },
        { "space", isspace }, { "xdigit", isxdigit }, { "print", isprint }, { "punct", ispunct }, { "cntrl", iscntrl },
        { "graph", isgraph },
    };
    if (n == 5 && !strncmp(name, "blank", 5)) return c == ' ' || c == '\t' ? 1 : 0;
    for (unsigned i = 0; i < sizeof cls / sizeof *cls; i++)
        if (strlen(cls[i].name) == n && !strncmp(cls[i].name, name, n)) return cls[i].is(c) ? 1 : 0;
    return -1;
}

static struct node *class_node(struct parser *ps, int idx) {
    struct node *n = mk(ps, N_CLASS);
    if (n) n->c = idx;
    return n;
}

/* A class for one of \w \W \s \S. */
static struct node *escape_class(struct parser *ps, int e) {
    int k = new_class(ps);
    if (k < 0) return NULL;
    for (int c = 0; c < 256; c++) {
        int in = e == 'w' || e == 'W' ? is_word(c) : isspace(c);
        if (in == (e == 'w' || e == 's')) SETBIT(ps->classes[k], c);
    }
    return class_node(ps, k);
}

static struct node *char_node(struct parser *ps, int c) {
    if ((ps->flags & RE_ICASE) && isalpha(c)) {
        int k = new_class(ps);
        if (k < 0) return NULL;
        SETBIT(ps->classes[k], tolower(c));
        SETBIT(ps->classes[k], toupper(c));
        return class_node(ps, k);
    }
    struct node *n = mk(ps, N_CHAR);
    if (n) n->c = (unsigned char)c;
    return n;
}

static struct node *bracket(struct parser *ps) {
    int k = new_class(ps);
    if (k < 0) return NULL;
    unsigned char *cls = ps->classes[k];
    int neg = 0, first = 1;
    if (ps->p < ps->end && *ps->p == '^') neg = 1, ps->p++;
    for (;;) {
        if (ps->p >= ps->end) { perr(ps, "Unmatched [, [^, [:, [., or [="); return NULL; }
        int c = (unsigned char)*ps->p;
        if (c == ']' && !first) { ps->p++; break; }
        first = 0;
        if (c == '[' && ps->p + 1 < ps->end && (ps->p[1] == ':' || ps->p[1] == '=' || ps->p[1] == '.')) {
            char kind = ps->p[1];
            const char *s = ps->p + 2, *e = s;
            while (e + 1 < ps->end && !(e[0] == kind && e[1] == ']')) e++;
            if (e + 1 >= ps->end) { perr(ps, "Unmatched [, [^, [:, [., or [="); return NULL; }
            ps->p = e + 2;
            if (kind == ':') {
                if (named_class(s, (size_t)(e - s), 'a') < 0) { perr(ps, "Invalid character class name"); return NULL; }
                for (int ch = 0; ch < 256; ch++)
                    if (named_class(s, (size_t)(e - s), ch) == 1) SETBIT(cls, ch);
                continue;
            }
            if (e - s != 1) { perr(ps, "Invalid collation character"); return NULL; }
            c = (unsigned char)*s;              /* [=c=] and [.c.]: the character itself */
        } else {
            ps->p++;
        }
        int hi = c;
        if (ps->p + 1 < ps->end && *ps->p == '-' && ps->p[1] != ']') {
            ps->p++;
            hi = (unsigned char)*ps->p++;
            if (hi == '[' && ps->p < ps->end && *ps->p == '.') {          /* [.c.] as a range end */
                if (ps->p + 2 < ps->end && ps->p[2] == '.') hi = (unsigned char)ps->p[1], ps->p += 4;
            }
            if (hi < c) { perr(ps, "Invalid range end"); return NULL; }
        }
        for (int ch = c; ch <= hi; ch++) {
            SETBIT(cls, ch);
            if (ps->flags & RE_ICASE) SETBIT(cls, tolower(ch)), SETBIT(cls, toupper(ch));
        }
    }
    if (neg) {
        for (int i = 0; i < 32; i++) cls[i] = (unsigned char)~cls[i];
        if (ps->flags & RE_NL_NEG) cls['\n' >> 3] &= (unsigned char)~(1u << ('\n' & 7));
    }
    return class_node(ps, k);
}

static struct node *cat(struct parser *ps, struct node *a, struct node *b) {
    if (!a) return b;
    if (!b) return a;
    struct node *n = mk(ps, N_CAT);
    if (n) n->a = a, n->b = b;
    return n;
}

static struct node *parse_alt(struct parser *ps, int depth);

static int at_alt_end(struct parser *ps) {
    const char *p = ps->p;
    if (p >= ps->end) return 1;
    if (ps->flags & RE_EXT) return *p == '|' || *p == ')' || (*p == '\n' && (ps->flags & RE_NL_ALT));
    if (*p == '\n' && (ps->flags & RE_NL_ALT)) return 1;
    return p + 1 < ps->end && p[0] == '\\' && (p[1] == '|' || p[1] == ')');
}

/* Parses "{m,n}" or "\{m,n\}" after ps->p has passed the opening brace. Returns 0 on success. For ERE an invalid
 * interval leaves the brace literal (as GNU does): returns 1 and restores ps->p. */
static int interval(struct parser *ps, int *min, int *max) {
    const char *save = ps->p;
    int ext = ps->flags & RE_EXT, lo = -1, hi;
    if (ps->p < ps->end && isdigit((unsigned char)*ps->p)) {
        lo = 0;
        while (ps->p < ps->end && isdigit((unsigned char)*ps->p)) lo = lo * 10 + (*ps->p++ - '0');
    }
    hi = lo;
    if (ps->p < ps->end && *ps->p == ',') {
        ps->p++;
        hi = -1;
        if (ps->p < ps->end && isdigit((unsigned char)*ps->p)) {
            hi = 0;
            while (ps->p < ps->end && isdigit((unsigned char)*ps->p)) hi = hi * 10 + (*ps->p++ - '0');
        }
        if (lo < 0) lo = 0;
    }
    int closed = ext ? ps->p < ps->end && *ps->p == '}' : ps->p + 1 < ps->end && ps->p[0] == '\\' && ps->p[1] == '}';
    if (lo < 0 || !closed) {
        if (ext) { ps->p = save; return 1; }
        perr(ps, "Unmatched \\{");
        return -1;
    }
    ps->p += ext ? 1 : 2;
    if (hi >= 0 && hi < lo) { perr(ps, "Invalid content of \\{\\}"); return -1; }
    if (lo > 255 || hi > 255) { perr(ps, "Regular expression too big"); return -1; }
    *min = lo;
    *max = hi;
    return 0;
}

/* at_start: first in its alternative (^ anchors in BRE); star_literal: nothing before that * could repeat. */
static struct node *parse_atom(struct parser *ps, int depth, int at_start, int star_literal) {
    int ext = ps->flags & RE_EXT;
    int c = (unsigned char)*ps->p++;
    struct node *n;
    if (ps->flags & RE_LITERAL) return char_node(ps, c);
    switch (c) {
    case '.':
        return mk(ps, N_ANY);
    case '[':
        return bracket(ps);
    case '^':
        if (ext || at_start) {
            n = mk(ps, N_ASSERT);
            if (n) n->c = A_BOL;
            return n;
        }
        return char_node(ps, c);
    case '$':
        if (ext || at_alt_end(ps)) {
            n = mk(ps, N_ASSERT);
            if (n) n->c = A_EOL;
            return n;
        }
        return char_node(ps, c);
    case '(':
        if (!ext) return char_node(ps, c);
        goto group;
    case '*': case '+': case '?':
        (void)star_literal;         /* reached only where nothing precedes to repeat: literal (GNU, both syntaxes) */
        return char_node(ps, c);
    case '{':
        return char_node(ps, c);
    case '\\':
        if (ps->p >= ps->end) { perr(ps, "Trailing backslash"); return NULL; }
        c = (unsigned char)*ps->p++;
        if (!ext && c == '(') goto group;
        switch (c) {
        case 'w': case 'W': case 's': case 'S':
            return escape_class(ps, c);
        case 'b': case 'B': case '<': case '>': case '`': case '\'':
            n = mk(ps, N_ASSERT);
            if (n) n->c = c == 'b' ? A_WORDB : c == 'B' ? A_NWORDB : c == '<' ? A_WBEG : c == '>' ? A_WEND : c == '`' ? A_BOL : A_EOL;
            return n;
        case 'n':
            if (ps->flags & RE_SED) return char_node(ps, '\n');
            break;
        case 't':
            if (ps->flags & RE_SED) return char_node(ps, '\t');
            break;
        }
        if (c >= '1' && c <= '9') { perr(ps, "back-references are not supported"); return NULL; }
        return char_node(ps, c);
    }
    return char_node(ps, c);
group: {
        if (depth > 200) { perr(ps, "Regular expression too big"); return NULL; }
        int g = ++ps->ngroups;
        struct node *inner = parse_alt(ps, depth + 1);
        if (ps->err) return inner;
        if (ext ? !(ps->p < ps->end && *ps->p == ')') : !(ps->p + 1 < ps->end && ps->p[0] == '\\' && ps->p[1] == ')')) {
            free_node(inner);
            perr(ps, ext ? "Unmatched ( or \\(" : "Unmatched ( or \\(");
            return NULL;
        }
        ps->p += ext ? 1 : 2;
        n = mk(ps, N_GROUP);
        if (n) n->a = inner, n->group = g;
        return n;
    }
}

/* One alternative: a sequence of repeated atoms. */
static struct node *parse_seq(struct parser *ps, int depth) {
    struct node *seq = NULL;
    int ext = ps->flags & RE_EXT, start = 1, star_literal = 1;
    while (!ps->err && !at_alt_end(ps)) {
        if (ext && *ps->p == ')' ) break;
        struct node *atom = parse_atom(ps, depth, start, star_literal);
        int was_bol = atom && atom->type == N_ASSERT && atom->c == A_BOL;
        start = 0;
        if (!ext && was_bol && ps->p < ps->end && *ps->p == '*') {   /* BRE: * right after a leading ^ is literal */
            ps->p++;
            seq = cat(ps, seq, atom);
            atom = char_node(ps, '*');
        }
        star_literal = 0;
        if (!atom) { free_node(seq); return NULL; }
        for (;;) {
            if (ps->p >= ps->end || (ps->flags & RE_LITERAL)) break;
            int min, max;
            const char *p = ps->p;
            if (*p == '*') { ps->p++; min = 0; max = -1; }
            else if (ext && *p == '+') { ps->p++; min = 1; max = -1; }
            else if (ext && *p == '?') { ps->p++; min = 0; max = 1; }
            else if (!ext && p + 1 < ps->end && p[0] == '\\' && p[1] == '+') { ps->p += 2; min = 1; max = -1; }
            else if (!ext && p + 1 < ps->end && p[0] == '\\' && p[1] == '?') { ps->p += 2; min = 0; max = 1; }
            else if (ext && *p == '{') {
                ps->p++;
                int r = interval(ps, &min, &max);
                if (r < 0) { free_node(seq); free_node(atom); return NULL; }
                if (r > 0) { ps->p = p; break; }               /* not an interval: the brace is literal */
            } else if (!ext && p + 1 < ps->end && p[0] == '\\' && p[1] == '{') {
                ps->p += 2;
                if (interval(ps, &min, &max)) { free_node(seq); free_node(atom); return NULL; }
            } else break;
            if (atom->type == N_ASSERT) continue;               /* ^* and the like: a repeated assertion is itself */
            struct node *r = mk(ps, N_REP);
            if (!r) { free_node(seq); free_node(atom); return NULL; }
            r->a = atom, r->min = min, r->max = max;
            atom = r;
        }
        seq = cat(ps, seq, atom);
    }
    return seq ? seq : mk(ps, N_EMPTY);
}

static struct node *parse_alt(struct parser *ps, int depth) {
    struct node *left = parse_seq(ps, depth);
    while (!ps->err && ps->p < ps->end) {
        int ext = ps->flags & RE_EXT;
        if (*ps->p == '\n' && (ps->flags & RE_NL_ALT)) ps->p++;
        else if (ext && *ps->p == '|') ps->p++;
        else if (!ext && ps->p + 1 < ps->end && ps->p[0] == '\\' && ps->p[1] == '|') ps->p += 2;
        else break;
        struct node *right = parse_seq(ps, depth);
        struct node *n = mk(ps, N_ALT);
        if (!n || !right) { free_node(left); free_node(right); free(n); return NULL; }
        n->a = left, n->b = right;
        left = n;
    }
    return left;
}

/* --- compiler --- */

struct emitter { struct inst *prog; int len, cap, err; };

static int emit(struct emitter *e, int op, int x, int y) {
    if (e->len == e->cap) {
        if (e->cap >= 200000) { e->err = 1; return e->len; }
        e->cap = e->cap ? e->cap * 2 : 64;
        void *np = realloc(e->prog, (size_t)e->cap * sizeof *e->prog);
        if (!np) { e->err = 1; return e->len; }
        e->prog = np;
    }
    e->prog[e->len] = (struct inst){ (unsigned char)op, x, y };
    return e->len++;
}

static void gen(struct emitter *e, struct node *n) {
    if (e->err) return;
    switch (n->type) {
    case N_CHAR: emit(e, I_CHAR, n->c, 0); break;
    case N_ANY: emit(e, I_ANY, 0, 0); break;
    case N_CLASS: emit(e, I_CLASS, n->c, 0); break;
    case N_ASSERT: emit(e, I_ASSERT, n->c, 0); break;
    case N_EMPTY: break;
    case N_CAT: gen(e, n->a); gen(e, n->b); break;
    case N_ALT: {
        int split = emit(e, I_SPLIT, 0, 0);
        e->prog[split].x = e->len;
        gen(e, n->a);
        int jmp = emit(e, I_JMP, 0, 0);
        if (e->err) return;
        e->prog[split].y = e->len;
        gen(e, n->b);
        if (e->err) return;
        e->prog[jmp].x = e->len;
        break;
    }
    case N_GROUP:
        emit(e, I_SAVE, 2 * n->group, 0);
        gen(e, n->a);
        emit(e, I_SAVE, 2 * n->group + 1, 0);
        break;
    case N_REP: {
        for (int i = 0; i < n->min; i++) gen(e, n->a);
        if (n->max < 0) {                                       /* x*: L1: split L2, L3; L2: x; jmp L1; L3: */
            int l1 = emit(e, I_SPLIT, 0, 0);
            if (e->err) return;
            e->prog[l1].x = e->len;
            gen(e, n->a);
            emit(e, I_JMP, l1, 0);
            if (e->err) return;
            e->prog[l1].y = e->len;
        } else {                                                /* (max - min) nested optionals */
            int opt = n->max - n->min, splits[256];
            for (int i = 0; i < opt; i++) {
                splits[i] = emit(e, I_SPLIT, 0, 0);
                if (e->err) return;
                e->prog[splits[i]].x = e->len;
                gen(e, n->a);
            }
            for (int i = 0; i < opt && !e->err; i++) e->prog[splits[i]].y = e->len;
        }
        break;
    }
    }
}

/* The longest run of literal bytes that every match must contain, from the top-level sequence. */
static void collect_must(struct node *n, char *run, size_t *rl, char *best, size_t *bl, int fold, unsigned char (*classes)[32]) {
    if (!n) return;
    if (n->type == N_CAT) {
        collect_must(n->a, run, rl, best, bl, fold, classes);
        collect_must(n->b, run, rl, best, bl, fold, classes);
        return;
    }
    int c = -1;
    if (n->type == N_CHAR) c = n->c;
    else if (n->type == N_CLASS && fold) {                       /* a folded letter: exactly {x, X} */
        int cnt = 0, any = -1;
        for (int ch = 0; ch < 256; ch++) if (HASBIT(classes[n->c], ch)) cnt++, any = ch;
        if (cnt == 2 && isalpha(any) && HASBIT(classes[n->c], tolower(any)) && HASBIT(classes[n->c], toupper(any))) c = tolower(any);
        else if (cnt == 1) c = any;
    } else if (n->type == N_GROUP) {
        collect_must(n->a, run, rl, best, bl, fold, classes);   /* a group is a sequence too */
        return;
    } else if (n->type == N_ASSERT || n->type == N_EMPTY) {
        return;                                                 /* zero width: the run goes on */
    }
    if (c >= 0 && *rl < 255) {
        run[(*rl)++] = (char)c;
        if (*rl > *bl) { memcpy(best, run, *rl); *bl = *rl; }
        return;
    }
    if (n->type == N_REP && n->min >= 1) {                     /* x+ x{2,}: x is required, but the run breaks */
        size_t r2 = 0;
        char tmp[256];
        collect_must(n->a, tmp, &r2, best, bl, fold, classes);
    }
    *rl = 0;
}

static int only_literal(struct node *n, int fold, unsigned char (*classes)[32]) {
    if (n->type == N_CAT) return only_literal(n->a, fold, classes) && only_literal(n->b, fold, classes);
    if (n->type == N_CHAR) return 1;
    if (n->type == N_EMPTY) return 1;
    if (n->type == N_CLASS && fold) {
        int cnt = 0, any = -1;
        for (int ch = 0; ch < 256; ch++) if (HASBIT(classes[n->c], ch)) cnt++, any = ch;
        return cnt == 2 && isalpha(any) && HASBIT(classes[n->c], tolower(any)) && HASBIT(classes[n->c], toupper(any));
    }
    return 0;
}

/* Which bytes can be first in a match; returns 1 if the program can match the empty string (then no skipping). */
static int first_set(const struct cb_re *re, int pc, unsigned char *set, unsigned char *seen) {
    for (;;) {
        if (seen[pc]) return 0;
        seen[pc] = 1;
        const struct inst *in = &re->prog[pc];
        switch (in->op) {
        case I_CHAR: SETBIT(set, in->x); return 0;
        case I_ANY: memset(set, 0xff, 32); return 0;
        case I_CLASS: for (int i = 0; i < 32; i++) set[i] |= re->classes[in->x][i]; return 0;
        case I_MATCH: return 1;
        case I_JMP: pc = in->x; break;
        case I_SPLIT:
            if (first_set(re, in->x, set, seen)) return 1;
            pc = in->y;
            break;
        default: pc++; break;                                   /* SAVE, ASSERT: zero width */
        }
    }
}

struct cb_re *cb_re_compile(const char *pat, size_t patlen, int flags, char *err, size_t errlen) {
    struct parser ps = { pat, pat + patlen, flags, 0, 0, err, errlen, NULL, 0, 0, NULL, 0, 0 };
    if (errlen) err[0] = 0;
    struct node *root = parse_alt(&ps, 0);
    if (!ps.err && ps.p < ps.end) perr(&ps, (flags & RE_EXT) ? "Unmatched ) or \\)" : "Unmatched ) or \\)");
    if (ps.err || !root) {
        free_node(root);
        free(ps.classes);
        if (!ps.err) snprintf(err, errlen, "out of memory");
        return NULL;
    }
    struct cb_re *re = calloc(1, sizeof *re);
    struct emitter e = { 0 };
    if (!re) { free_node(root); free(ps.classes); snprintf(err, errlen, "out of memory"); return NULL; }
    re->flags = flags;
    re->ngroups = ps.ngroups;
    re->classes = ps.classes;
    re->nclasses = ps.nclasses;
    if (flags & RE_WORD) emit(&e, I_ASSERT, A_NOTWORD_BEFORE, 0);
    if (flags & RE_LINE) emit(&e, I_ASSERT, A_BOL, 0);
    emit(&e, I_SAVE, 0, 0);
    gen(&e, root);
    emit(&e, I_SAVE, 1, 0);
    if (flags & RE_LINE) emit(&e, I_ASSERT, A_EOL, 0);
    if (flags & RE_WORD) emit(&e, I_ASSERT, A_NOTWORD_AFTER, 0);
    emit(&e, I_MATCH, 0, 0);
    if (e.err) {
        free_node(root);
        cb_re_free(re);
        free(e.prog);
        snprintf(err, errlen, "Regular expression too big");
        return NULL;
    }
    re->prog = e.prog;
    re->plen = e.len;
    char run[256], best[256];
    size_t rl = 0, bl = 0;
    int fold = (flags & RE_ICASE) != 0;
    collect_must(root, run, &rl, best, &bl, fold, re->classes);
    if (bl) {
        re->must = malloc(bl + 1);
        if (re->must) memcpy(re->must, best, bl), re->must[bl] = 0, re->mustlen = bl;
    }
    re->literal = re->must && !(flags & (RE_WORD | RE_LINE)) && only_literal(root, fold, re->classes) &&
                  re->mustlen == patlen;
    unsigned char *seen = calloc((size_t)re->plen, 1);
    if (seen) {
        re->can_empty = first_set(re, 0, re->first, seen);
        re->use_first = !re->can_empty;
        free(seen);
    }
    re->anchored = root->type == N_ASSERT && root->c == A_BOL;
    if (root->type == N_CAT) {
        struct node *l = root;
        while (l->type == N_CAT) l = l->a;
        re->anchored = l->type == N_ASSERT && l->c == A_BOL;
    }
    if (flags & RE_LINE) re->anchored = 1;
    free_node(root);
    return re;
}

void cb_re_free(struct cb_re *re) {
    if (!re) return;
    free(re->prog);
    free(re->classes);
    free(re->must);
    free(re->ibuf);
    free(re->cbuf);
    free(re);
}

int cb_re_nsub(const struct cb_re *re) { return re->ngroups; }

const char *cb_re_must(const struct cb_re *re, size_t *len, int *whole) {
    *len = re->mustlen;
    *whole = re->literal;
    return re->must;
}

/* --- matcher --- */

static int assert_ok(int kind, const unsigned char *s, size_t len, size_t i, int notbol) {
    int before = i > 0 && is_word(s[i - 1]), after = i < len && is_word(s[i]);
    switch (kind) {
    case A_BOL: return i == 0 && !notbol;
    case A_EOL: return i == len;
    case A_WORDB: return before != after;
    case A_NWORDB: return before == after;
    case A_WBEG: return !before && after;
    case A_WEND: return before && !after;
    case A_NOTWORD_BEFORE: return !before;
    case A_NOTWORD_AFTER: return !after;
    }
    return 0;
}

struct vm {
    const struct cb_re *re;
    const unsigned char *s;
    size_t len;
    int nsave, notbol;
    int *mark;                      /* generation per pc */
    int gen;
};

struct tlist { int n; int *pc; size_t *caps; };

/* Adds the thread at pc (and everything reachable without consuming input) to l, in priority order. */
static void addthread(struct vm *vm, struct tlist *l, int pc, size_t *caps, size_t i) {
    /* explicit stack to survive long chains of splits */
    struct frame { int pc; int slot; size_t old; } stack[512];
    int sp = 0;
    for (;;) {
        if (vm->mark[pc] != vm->gen) {
            vm->mark[pc] = vm->gen;
            const struct inst *in = &vm->re->prog[pc];
            switch (in->op) {
            case I_JMP:
                pc = in->x;
                continue;
            case I_SPLIT:
                if (sp < 512) {
                    stack[sp++] = (struct frame){ in->y, -1, 0 };
                    pc = in->x;
                    continue;
                }
                /* too deep: fall back to recursion for the second branch */
                addthread(vm, l, in->y, caps, i);
                pc = in->x;
                continue;
            case I_SAVE:
                if (in->x < vm->nsave) {
                    if (sp < 512) {
                        stack[sp++] = (struct frame){ -1, in->x, caps[in->x] };
                        caps[in->x] = i;
                        pc++;
                        continue;
                    }
                    size_t old = caps[in->x];
                    caps[in->x] = i;
                    addthread(vm, l, pc + 1, caps, i);
                    caps[in->x] = old;
                    break;
                }
                pc++;
                continue;
            case I_ASSERT:
                if (assert_ok(in->x, vm->s, vm->len, i, vm->notbol)) { pc++; continue; }
                break;
            default: {
                int k = l->n++;
                l->pc[k] = pc;
                if (vm->nsave) memcpy(l->caps + (size_t)k * (size_t)vm->nsave, caps, (size_t)vm->nsave * sizeof *caps);
                break;
            }
            }
        }
        /* pop: restore saved slots, take the next pending branch */
        for (;;) {
            if (!sp) return;
            struct frame f = stack[--sp];
            if (f.slot >= 0) { caps[f.slot] = f.old; continue; }
            pc = f.pc;
            break;
        }
    }
}

int cb_re_exec(const struct cb_re *cre, const char *text, size_t len, size_t start, int eflags, size_t *m, int nm) {
    struct cb_re *re = (struct cb_re *)cre;    /* only the scratch buffers change */
    int nsave = nm > 0 ? 2 * nm : 0;
    if (nsave > 2 * (re->ngroups + 1)) nsave = 2 * (re->ngroups + 1);
    struct vm vm = { re, (const unsigned char *)text, len, nsave, (eflags & RE_NOTBOL) != 0, NULL, 0 };
    size_t plen = (size_t)re->plen;
    if (!re->ibuf) {
        re->ibuf = malloc(plen * sizeof(int) * 3);
        if (!re->ibuf) return -1;
    }
    size_t need = plen * 2 * (size_t)nsave + (size_t)nsave * 2;
    if (nsave && re->cbuf_len < need) {
        free(re->cbuf);
        re->cbuf = malloc(need * sizeof(size_t));
        re->cbuf_len = re->cbuf ? need : 0;
        if (!re->cbuf) return -1;
    }
    int *buf = re->ibuf;
    size_t *cbuf = nsave ? re->cbuf : NULL;
    vm.mark = buf;
    for (size_t k = 0; k < plen; k++) vm.mark[k] = -1;
    struct tlist a = { 0, buf + plen, cbuf }, b = { 0, buf + 2 * plen, cbuf ? cbuf + plen * (size_t)nsave : NULL };
    struct tlist *cl = &a, *nl = &b;
    size_t *tmp = cbuf ? cbuf + 2 * plen * (size_t)nsave : NULL, *best = tmp ? tmp + nsave : NULL;
    int found = 0;
    size_t best_s = 0, best_e = 0;
    for (size_t i = start;; i++) {
        if (!found && (!re->anchored || i == start)) {
            if (re->use_first && !cl->n) {              /* nothing running: skip to a byte that can start a match */
                while (i < len && !HASBIT(re->first, vm.s[i])) i++;
                if (i >= len) break;                    /* a match needs at least one byte */
            }
            vm.gen++;
            for (int k = 0; k < cl->n; k++) vm.mark[cl->pc[k]] = vm.gen;   /* earlier starts keep their pcs */
            if (tmp) for (int k = 0; k < nsave; k++) tmp[k] = (size_t)-1;
            addthread(&vm, cl, 0, tmp, i);
        }
        if (!cl->n) {
            if (found || i >= len || re->anchored) break;
            continue;
        }
        vm.gen++;
        nl->n = 0;
        int c = i < len ? vm.s[i] : -1;
        for (int k = 0; k < cl->n; k++) {
            const struct inst *in = &re->prog[cl->pc[k]];
            size_t *caps = nsave ? cl->caps + (size_t)k * (size_t)nsave : NULL;
            switch (in->op) {
            case I_MATCH: {
                size_t s0 = nsave ? caps[0] : 0;
                if (!found || s0 < best_s || (s0 == best_s && i > best_e)) {
                    found = 1;
                    best_s = s0;
                    best_e = i;
                    if (nsave) memcpy(best, caps, (size_t)nsave * sizeof *caps);
                    if (!nm) return 1;              /* only "is there a match": the first one will do */
                }
                break;      /* lower-priority threads may still reach a longer match from the same start */
            }
            case I_CHAR:
                if (c == in->x) addthread(&vm, nl, cl->pc[k] + 1, caps, i + 1);
                break;
            case I_ANY:
                if (c >= 0 && !((re->flags & RE_NL_NEG) && c == '\n')) addthread(&vm, nl, cl->pc[k] + 1, caps, i + 1);
                break;
            case I_CLASS:
                if (c >= 0 && HASBIT(re->classes[in->x], c)) addthread(&vm, nl, cl->pc[k] + 1, caps, i + 1);
                break;
            }
        }
        struct tlist *t = cl;
        cl = nl;
        nl = t;
        if (i >= len) break;
        if (found && nsave) {                       /* threads that started later than the match cannot win */
            int w = 0;
            for (int k = 0; k < cl->n; k++) {
                size_t *caps = cl->caps + (size_t)k * (size_t)nsave;
                if (caps[0] > best_s) continue;
                if (w != k) {
                    cl->pc[w] = cl->pc[k];
                    memcpy(cl->caps + (size_t)w * (size_t)nsave, caps, (size_t)nsave * sizeof *caps);
                }
                w++;
            }
            cl->n = w;
        }
    }
    if (found && nm > 0) {
        for (int k = 0; k < 2 * nm; k++) m[k] = k < nsave ? best[k] : (size_t)-1;
        m[0] = best_s;
        m[1] = best_e;
    }
    return found;
}
