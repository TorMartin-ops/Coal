/* DEFLATE (RFC 1951) and the gzip container (RFC 1952), for gzip, gunzip, zcat and tar -z.
 *
 * inflate: stored, fixed and dynamic Huffman blocks, streaming from a reader callback to a writer callback with a
 * 32 KiB window; checks the gzip CRC-32 and length, and reads concatenated members as gzip does.
 * deflate: LZ77 with hash chains over a 32 KiB window (lazy matching), emitted as fixed-Huffman blocks. Output is
 * valid gzip that any inflater reads; it is larger than gzip -6's (no dynamic Huffman tables), by about 10-20 % on
 * source code. */

#include "cb.h"
#include "deflate.h"

/* --- CRC-32 --- */

static unsigned int crc_table[256];

static void crc_init(void) {
    if (crc_table[1]) return;
    for (unsigned n = 0; n < 256; n++) {
        unsigned c = n;
        for (int k = 0; k < 8; k++) c = c & 1 ? 0xedb88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
}

unsigned int cb_crc32(unsigned int crc, const unsigned char *p, size_t n) {
    crc_init();
    crc = ~crc;
    while (n--) crc = crc_table[(crc ^ *p++) & 0xff] ^ (crc >> 8);
    return ~crc;
}

/* --- inflate --- */

struct inf {
    cb_read_fn rd;
    void *rdctx;
    cb_write_fn wr;
    void *wrctx;
    unsigned char in[65536];
    size_t inlen, inpos;
    int ineof;
    unsigned long bitbuf;
    int bitcnt;
    unsigned char pb[8];                /* whole bytes read ahead into bitbuf, given back at the end of a stream */
    int pbn, pbi;
    unsigned char win[65536];           /* output window: flushed when full, last 32 KiB kept */
    size_t wpos, wdone;                 /* write position; bytes of win already written out */
    unsigned int crc;
    unsigned long long total;
    const char *err;
};

static int inbyte(struct inf *s) {
    if (s->pbi < s->pbn) return s->pb[s->pbi++];
    if (s->inpos == s->inlen) {
        if (s->ineof) return -1;
        ssize_t r = s->rd(s->rdctx, s->in, sizeof s->in);
        if (r <= 0) { s->ineof = 1; return -1; }
        s->inlen = (size_t)r;
        s->inpos = 0;
    }
    return s->in[s->inpos++];
}

/* Refills the input buffer; -1 at the end. */
static int inbyte_peek_fill(struct inf *s) {
    if (s->ineof) return -1;
    ssize_t r = s->rd(s->rdctx, s->in, sizeof s->in);
    if (r <= 0) { s->ineof = 1; return -1; }
    s->inlen = (size_t)r;
    s->inpos = 0;
    return 0;
}

static int need(struct inf *s, int n) {
    while (s->bitcnt < n) {
        int b = inbyte(s);
        if (b < 0) { s->err = "unexpected end of file"; return -1; }
        s->bitbuf |= (unsigned long)b << s->bitcnt;
        s->bitcnt += 8;
    }
    return 0;
}

static int bits(struct inf *s, int n) {
    if (need(s, n)) return -1;
    int v = (int)(s->bitbuf & ((1ul << n) - 1));
    s->bitbuf >>= n;
    s->bitcnt -= n;
    return v;
}

static int flush_win(struct inf *s) {
    size_t n = s->wpos - s->wdone;
    if (!n) return 0;
    if (s->wr(s->wrctx, s->win + s->wdone, n) < 0) { s->err = "write error"; return -1; }
    s->crc = cb_crc32(s->crc, s->win + s->wdone, n);
    s->wdone = s->wpos;
    return 0;
}

static int put(struct inf *s, int c) {
    s->win[s->wpos++] = (unsigned char)c;
    s->total++;
    if (s->wpos == sizeof s->win) {                 /* keep the last 32 KiB for back references */
        if (flush_win(s)) return -1;
        memmove(s->win, s->win + 32768, 32768);
        s->wpos = s->wdone = 32768;
    }
    return 0;
}

#define FASTBITS 10
struct huff { short count[16], symbol[288]; short fast[1 << FASTBITS]; };   /* fast: len << 9 | symbol, or -1 */

static int build(struct huff *h, const short *len, int n) {
    short offs[16];
    for (int i = 0; i < 16; i++) h->count[i] = 0;
    for (int i = 0; i < n; i++) h->count[len[i]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int i = 1; i < 16; i++) {
        left <<= 1;
        left -= h->count[i];
        if (left < 0) return -1;                    /* over-subscribed */
    }
    offs[1] = 0;
    for (int i = 1; i < 15; i++) offs[i + 1] = (short)(offs[i] + h->count[i]);
    for (int i = 0; i < n; i++) if (len[i]) h->symbol[offs[len[i]]++] = (short)i;
    /* canonical codes, bit-reversed into a table indexed by the next FASTBITS input bits */
    for (int i = 0; i < (1 << FASTBITS); i++) h->fast[i] = -1;
    int code = 0, next[16];
    code = 0;
    for (int l = 1; l < 16; l++) { next[l] = code; code = (code + h->count[l]) << 1; }
    for (int i = 0; i < n; i++) {
        int l = len[i];
        if (!l || l > FASTBITS) { if (l) next[l]++; continue; }
        int c = next[l]++, r = 0;
        for (int k = 0; k < l; k++) r |= ((c >> k) & 1) << (l - 1 - k);
        for (int idx = r; idx < (1 << FASTBITS); idx += 1 << l) h->fast[idx] = (short)(l << 9 | i);
    }
    return left;
}

static int decode(struct inf *s, const struct huff *h) {
    while (s->bitcnt < FASTBITS) {                  /* fill without failing: the stream may end sooner */
        int b;
        if (s->pbi < s->pbn) b = s->pb[s->pbi++];
        else if (s->inpos == s->inlen && (s->ineof || inbyte_peek_fill(s) < 0)) break;
        else b = s->in[s->inpos++];
        s->bitbuf |= (unsigned long)b << s->bitcnt;
        s->bitcnt += 8;
    }
    if (s->bitcnt >= FASTBITS) {
        int e = h->fast[s->bitbuf & ((1u << FASTBITS) - 1)];
        if (e >= 0) {
            s->bitbuf >>= e >> 9;
            s->bitcnt -= e >> 9;
            return e & 511;
        }
    }
    int code = 0, first = 0, index = 0;
    for (int len = 1; len < 16; len++) {
        int b = bits(s, 1);
        if (b < 0) return -1;
        code |= b;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->err = "invalid Huffman code";
    return -1;
}

static const short lbase[29] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258 };
static const short lext[29] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0 };
static const short dbase[30] = { 1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577 };
static const short dext[30] = { 0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13 };

static int codes(struct inf *s, const struct huff *lc, const struct huff *dc) {
    for (;;) {
        int sym = decode(s, lc);
        if (sym < 0) return -1;
        if (sym < 256) { if (put(s, sym)) return -1; continue; }
        if (sym == 256) return 0;
        sym -= 257;
        if (sym >= 29) { s->err = "invalid length code"; return -1; }
        int e = bits(s, lext[sym]);
        if (e < 0) return -1;
        int len = lbase[sym] + e;
        int ds = decode(s, dc);
        if (ds < 0) return -1;
        if (ds >= 30) { s->err = "invalid distance code"; return -1; }
        e = bits(s, dext[ds]);
        if (e < 0) return -1;
        size_t dist = (size_t)(dbase[ds] + e);
        if (dist > s->total || dist > 32768) { s->err = "invalid distance"; return -1; }
        while (len--) {
            if (put(s, s->win[s->wpos - dist])) return -1;
        }
    }
}

static int block_stored(struct inf *s) {
    /* to the byte boundary; whole bytes already in bitbuf come first */
    s->bitbuf >>= s->bitcnt % 8;
    s->bitcnt -= s->bitcnt % 8;
    int k = 0;
    unsigned char ahead[8];
    while (s->bitcnt >= 8) { ahead[k++] = (unsigned char)s->bitbuf; s->bitbuf >>= 8; s->bitcnt -= 8; }
    s->bitbuf = 0;
    s->bitcnt = 0;
    if (k) {                                        /* prepend to any pushback not yet consumed */
        unsigned char rest[8];
        int r = s->pbn - s->pbi;
        memcpy(rest, s->pb + s->pbi, (size_t)r);
        memcpy(s->pb, ahead, (size_t)k);
        memcpy(s->pb + k, rest, (size_t)r);
        s->pbn = k + r;
        s->pbi = 0;
    }
    int a = inbyte(s), b = inbyte(s), c = inbyte(s), d = inbyte(s);
    if (d < 0) { s->err = "unexpected end of file"; return -1; }
    unsigned len = (unsigned)(a | b << 8), nlen = (unsigned)(c | d << 8);
    if (len != (~nlen & 0xffff)) { s->err = "invalid stored block"; return -1; }
    while (len--) {
        int x = inbyte(s);
        if (x < 0) { s->err = "unexpected end of file"; return -1; }
        if (put(s, x)) return -1;
    }
    return 0;
}

static int block_fixed(struct inf *s) {
    static struct huff lc, dc;
    static int built;
    if (!built) {
        short len[288];
        int i = 0;
        for (; i < 144; i++) len[i] = 8;
        for (; i < 256; i++) len[i] = 9;
        for (; i < 280; i++) len[i] = 7;
        for (; i < 288; i++) len[i] = 8;
        build(&lc, len, 288);
        for (i = 0; i < 30; i++) len[i] = 5;
        build(&dc, len, 30);
        built = 1;
    }
    return codes(s, &lc, &dc);
}

static int block_dynamic(struct inf *s) {
    static const short order[19] = { 16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15 };
    short len[320];
    struct huff lc, dc;
    int nlen = bits(s, 5), ndist = bits(s, 5), ncode = bits(s, 4);
    if (ncode < 0) return -1;
    nlen += 257, ndist += 1, ncode += 4;
    if (nlen > 286 || ndist > 30) { s->err = "bad counts"; return -1; }
    int i = 0;
    for (; i < ncode; i++) { int b = bits(s, 3); if (b < 0) return -1; len[order[i]] = (short)b; }
    for (; i < 19; i++) len[order[i]] = 0;
    if (build(&lc, len, 19) != 0) { s->err = "incomplete code length codes"; return -1; }
    for (i = 0; i < nlen + ndist;) {
        int sym = decode(s, &lc);
        if (sym < 0) return -1;
        if (sym < 16) { len[i++] = (short)sym; continue; }
        int l = 0, rep;
        if (sym == 16) {
            if (!i) { s->err = "repeat with no first length"; return -1; }
            l = len[i - 1];
            rep = 3 + bits(s, 2);
        } else if (sym == 17) rep = 3 + bits(s, 3);
        else rep = 11 + bits(s, 7);
        if (rep < 3 || i + rep > nlen + ndist) { s->err = "too many lengths"; return -1; }
        while (rep--) len[i++] = (short)l;
    }
    if (!len[256]) { s->err = "no end-of-block code"; return -1; }
    int r = build(&lc, len, nlen);
    if (r < 0 || (r > 0 && nlen - lc.count[0] != 1)) { s->err = "incomplete literal/length code"; return -1; }
    r = build(&dc, len + nlen, ndist);
    if (r < 0 || (r > 0 && ndist - dc.count[0] != 1)) { s->err = "incomplete distance code"; return -1; }
    return codes(s, &lc, &dc);
}

/* One raw DEFLATE stream. */
static int inflate_stream(struct inf *s) {
    int last;
    do {
        last = bits(s, 1);
        int type = bits(s, 2);
        if (type < 0) return -1;
        int r = type == 0 ? block_stored(s) : type == 1 ? block_fixed(s) : type == 2 ? block_dynamic(s) : (s->err = "invalid block type", -1);
        if (r) return -1;
    } while (!last);
    return 0;
}

int cb_gunzip(cb_read_fn rd, void *rdctx, cb_write_fn wr, void *wrctx, const char **err) {
    struct inf *s = calloc(1, sizeof *s);
    if (!s) { *err = "out of memory"; return -1; }
    s->rd = rd, s->rdctx = rdctx, s->wr = wr, s->wrctx = wrctx;
    int members = 0, rc = 0;
    for (;;) {
        int id1 = inbyte(s);
        if (id1 < 0 && members) break;              /* end after a complete member */
        int id2 = inbyte(s);
        if (id1 != 0x1f || id2 != 0x8b) {
            if (members) break;                     /* trailing garbage after a member: gzip warns; we stop */
            s->err = "not in gzip format";
            rc = -1;
            break;
        }
        int cm = inbyte(s), flg = inbyte(s);
        for (int i = 0; i < 6; i++) inbyte(s);      /* mtime, xfl, os */
        if (cm != 8) { s->err = "unknown method"; rc = -1; break; }
        if (flg & 4) { int lo = inbyte(s), hi = inbyte(s); for (int n = lo | hi << 8; n > 0; n--) inbyte(s); }
        if (flg & 8) { int c; while ((c = inbyte(s)) > 0) {} }
        if (flg & 16) { int c; while ((c = inbyte(s)) > 0) {} }
        if (flg & 2) { inbyte(s); inbyte(s); }
        s->bitbuf = 0, s->bitcnt = 0, s->crc = 0, s->total = 0, s->wpos = 0, s->wdone = 0;
        if (inflate_stream(s) || flush_win(s)) { rc = -1; break; }
        /* the trailer starts at the next byte boundary; whole bytes already in bitbuf belong to it */
        s->bitbuf >>= s->bitcnt % 8;
        s->bitcnt -= s->bitcnt % 8;
        s->pbn = s->pbi = 0;
        while (s->bitcnt >= 8) {
            s->pb[s->pbn++] = (unsigned char)s->bitbuf;
            s->bitbuf >>= 8;
            s->bitcnt -= 8;
        }
        s->bitbuf = 0, s->bitcnt = 0;
        unsigned char t[8];
        for (int i = 0; i < 8; i++) {
            int b = inbyte(s);
            if (b < 0) { s->err = "unexpected end of file"; rc = -1; break; }
            t[i] = (unsigned char)b;
        }
        if (rc) break;
        unsigned int crc = (unsigned)t[0] | (unsigned)t[1] << 8 | (unsigned)t[2] << 16 | (unsigned)t[3] << 24;
        unsigned int isize = (unsigned)t[4] | (unsigned)t[5] << 8 | (unsigned)t[6] << 16 | (unsigned)t[7] << 24;
        if (crc != s->crc) { s->err = "invalid compressed data--crc error"; rc = -1; break; }
        if (isize != (unsigned int)s->total) { s->err = "invalid compressed data--length error"; rc = -1; break; }
        members++;
    }
    *err = s->err;
    free(s);
    return rc;
}

/* --- deflate (LZ77 + fixed Huffman) --- */

#define WSIZE 32768
#define HBITS 15
#define MINMATCH 3
#define MAXMATCH 258
#define MAXCHAIN 64

struct def {
    cb_write_fn wr;
    void *wrctx;
    unsigned char out[65536];
    size_t outn;
    unsigned long bitbuf;
    int bitcnt, err;
};

static void out_flush(struct def *d) {
    if (d->outn && d->wr(d->wrctx, d->out, d->outn) < 0) d->err = 1;
    d->outn = 0;
}

static void putbits(struct def *d, unsigned long v, int n) {
    d->bitbuf |= v << d->bitcnt;
    d->bitcnt += n;
    while (d->bitcnt >= 8) {
        d->out[d->outn++] = (unsigned char)d->bitbuf;
        if (d->outn == sizeof d->out) out_flush(d);
        d->bitbuf >>= 8;
        d->bitcnt -= 8;
    }
}

static unsigned rev(unsigned v, int n) {
    unsigned r = 0;
    for (int i = 0; i < n; i++) r |= ((v >> i) & 1) << (n - 1 - i);
    return r;
}

static void put_lit(struct def *d, int sym) {          /* fixed literal/length code, MSB first */
    if (sym < 144) putbits(d, rev(0x30 + (unsigned)sym, 8), 8);
    else if (sym < 256) putbits(d, rev(0x190 + (unsigned)sym - 144, 9), 9);
    else if (sym < 280) putbits(d, rev((unsigned)sym - 256, 7), 7);
    else putbits(d, rev(0xc0 + (unsigned)sym - 280, 8), 8);
}

static void put_match(struct def *d, int len, int dist) {
    int i = 28;
    while (lbase[i] > len) i--;
    put_lit(d, 257 + i);
    if (lext[i]) putbits(d, (unsigned long)(len - lbase[i]), lext[i]);
    int k = 29;
    while (dbase[k] > dist) k--;
    putbits(d, rev((unsigned)k, 5), 5);
    if (dext[k]) putbits(d, (unsigned long)(dist - dbase[k]), dext[k]);
}

ssize_t cb_fd_read(void *ctx, void *buf, size_t n) {
    for (;;) {
        ssize_t r = read(*(int *)ctx, buf, n);
        if (r < 0 && errno == EINTR) continue;
        return r;
    }
}

int cb_fd_write(void *ctx, const void *buf, size_t n) { return cb_write_all(*(int *)ctx, buf, n); }

int cb_gzip(cb_read_fn rd, void *rdctx, cb_write_fn wr, void *wrctx, const char *name, const char **err) {
    struct def *d = calloc(1, sizeof *d);
    unsigned char *win = malloc(3 * WSIZE + MAXMATCH);
    int *head = malloc((1u << HBITS) * sizeof(int)), *prev = malloc((3 * WSIZE + MAXMATCH) * sizeof(int));
    *err = NULL;
    if (!d || !win || !head || !prev) { *err = "out of memory"; free(d); free(win); free(head); free(prev); return -1; }
    for (unsigned i = 0; i < (1u << HBITS); i++) head[i] = -1;
    for (unsigned i = 0; i < 3 * WSIZE + MAXMATCH; i++) prev[i] = -1;
    d->wr = wr, d->wrctx = wrctx;
    unsigned char hdr[10] = { 0x1f, 0x8b, 8, name ? 8 : 0, 0, 0, 0, 0, 0, 3 };
    memcpy(d->out, hdr, 10);
    d->outn = 10;
    if (name) {
        const char *b = cb_base(name);
        size_t bl = strlen(b);
        if (bl > 1000) bl = 1000;
        memcpy(d->out + d->outn, b, bl);
        d->outn += bl;
        d->out[d->outn++] = 0;
    }
    putbits(d, 1, 1);                               /* one final block, fixed Huffman */
    putbits(d, 1, 2);
    unsigned int crc = 0;
    unsigned long long total = 0;
    size_t len = 0, pos = 0;                        /* bytes in win, position being coded */
    int eof = 0;
    while (!d->err) {
        /* keep at least MAXMATCH bytes of lookahead */
        while (!eof && len - pos < MAXMATCH + 1 && len < 3 * WSIZE) {
            ssize_t r = rd(rdctx, win + len, 3 * WSIZE - len);
            if (r < 0) { *err = "read error"; d->err = 1; break; }
            if (!r) { eof = 1; break; }
            crc = cb_crc32(crc, win + len, (size_t)r);
            total += (unsigned long long)r;
            len += (size_t)r;
        }
        if (pos >= len) break;
        if (pos >= 2 * WSIZE) {                     /* slide the window by 32 KiB */
            memmove(win, win + WSIZE, len - WSIZE);
            len -= WSIZE;
            pos -= WSIZE;
            for (unsigned i = 0; i < (1u << HBITS); i++) head[i] = head[i] >= WSIZE ? head[i] - WSIZE : -1;
            for (size_t i = 0; i + WSIZE < 3 * WSIZE + MAXMATCH; i++) {
                int p = prev[i + WSIZE];
                prev[i] = p >= WSIZE ? p - WSIZE : -1;
            }
            continue;
        }
        int best = 0, bdist = 0;
        if (len - pos >= MINMATCH) {
            unsigned h = ((unsigned)win[pos] << 10 ^ (unsigned)win[pos + 1] << 5 ^ win[pos + 2]) & ((1u << HBITS) - 1);
            int cand = head[h], chain = MAXCHAIN;
            size_t maxlen = len - pos < MAXMATCH ? len - pos : MAXMATCH;
            while (cand >= 0 && chain-- && pos - (size_t)cand <= WSIZE) {
                const unsigned char *a = win + cand, *b = win + pos;
                if (a[best] == b[best] && a[0] == b[0]) {
                    size_t l = 0;
                    while (l < maxlen && a[l] == b[l]) l++;
                    if ((int)l > best) { best = (int)l; bdist = (int)(pos - (size_t)cand); if (l == maxlen) break; }
                }
                cand = prev[cand];
            }
            prev[pos] = head[h];
            head[h] = (int)pos;
        }
        if (best >= MINMATCH) {
            put_match(d, best, bdist);
            /* insert the skipped positions into the hash chains */
            for (size_t k = pos + 1; k < pos + (size_t)best && k + 2 < len; k++) {
                unsigned h = ((unsigned)win[k] << 10 ^ (unsigned)win[k + 1] << 5 ^ win[k + 2]) & ((1u << HBITS) - 1);
                prev[k] = head[h];
                head[h] = (int)k;
            }
            pos += (size_t)best;
        } else {
            put_lit(d, win[pos]);
            pos++;
        }
    }
    put_lit(d, 256);
    if (d->bitcnt) putbits(d, 0, 8 - d->bitcnt);
    unsigned char t[8];
    for (int i = 0; i < 4; i++) t[i] = (unsigned char)(crc >> (8 * i)), t[4 + i] = (unsigned char)(total >> (8 * i));
    for (int i = 0; i < 8; i++) putbits(d, t[i], 8);
    out_flush(d);
    int rc = d->err ? -1 : 0;
    if (d->err && !*err) *err = "write error";
    free(d); free(win); free(head); free(prev);
    return rc;
}
