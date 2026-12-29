/*
 * agentd - the guest side of the Coal agent protocol (docs/agent-vm/protocol.md).
 *
 * Serves length-prefixed JSON frames on a byte-stream link (the serial port
 * /dev/ttyS1 by default) so a host gateway can run commands, manage background
 * jobs and move files. Requests are multiplexed: every response carries the
 * request's "id", and a slow request (exec, job.wait) does not hold up the others.
 *
 * One event loop polls the link, the output pipes of running commands and a
 * self-pipe that SIGCHLD writes to; it never blocks anywhere else.
 *
 * The daemon talks to the Linux x86_64 system call ABI directly and needs
 * nothing from libc, so the same source also builds and runs on a Linux host
 * (see test/).
 */

#define NULL ((void *)0)
typedef unsigned long size_t;
typedef unsigned char u8;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef long long s64;

#define offsetof(t, m) __builtin_offsetof(t, m)

/* --- Linux x86_64 system calls ---------------------------------------------- */

#include <libc/syscall_numbers.h>

enum {
    O_RDONLY = 0, O_WRONLY = 1, O_RDWR = 2, O_CREAT = 0x40, O_NOCTTY = 0x100,
    O_TRUNC = 0x200, O_APPEND = 0x400, O_NONBLOCK = 0x800, O_DIRECTORY = 0x10000, O_NOFOLLOW = 0x20000,
    O_CLOEXEC = 0x80000, O_EXCL = 0x80, AT_FDCWD = -100, AT_REMOVEDIR = 0x200, AT_SYMLINK_NOFOLLOW = 0x100,
    TCGETS = 0x5401, TCSETS = 0x5402, F_SETFL = 4,
    POLLIN = 1, POLLHUP = 0x10, WNOHANG = 1,
    SIGKILL = 9, SIGTERM = 15, SIGCHLD = 17, SIGXCPU = 24,
    SA_SIGINFO = 4, SA_RESTORER = 0x04000000,
    RLIMIT_CPU = 0, RLIMIT_NPROC = 6, RLIMIT_NOFILE = 7, RLIMIT_AS = 9, SOCK_CLOEXEC = 0x80000,
};

static long sc(long n, long a, long b, long c, long d, long e) {
    long r;
    register long r10 __asm__("r10") = d;
    register long r8 __asm__("r8") = e;
    __asm__ volatile ("syscall" : "=a"(r)
                      : "a"(n), "D"(a), "S"(b), "d"(c), "r"(r10), "r"(r8)
                      : "rcx", "r11", "memory", "cc");
    return r;
}

#define SYS1(n, a)          sc(n, (long)(a), 0, 0, 0, 0)
#define SYS2(n, a, b)       sc(n, (long)(a), (long)(b), 0, 0, 0)
#define SYS3(n, a, b, c)    sc(n, (long)(a), (long)(b), (long)(c), 0, 0)
#define SYS4(n, a, b, c, d) sc(n, (long)(a), (long)(b), (long)(c), (long)(d), 0)
#define SYS5(n, a, b, c, d, e) sc(n, (long)(a), (long)(b), (long)(c), (long)(d), (long)(e))

static long anon_map(size_t len) {
    register long r10 __asm__("r10") = 0x22;           /* MAP_PRIVATE | MAP_ANONYMOUS */
    register long r8 __asm__("r8") = -1;
    register long r9 __asm__("r9") = 0;
    long r;
    __asm__ volatile ("syscall" : "=a"(r)
                      : "a"(SYS_MMAP), "D"(0), "S"(len), "d"(3), "r"(r10), "r"(r8), "r"(r9)
                      : "rcx", "r11", "memory", "cc");
    return r;
}

/* Linux x86_64 struct stat (144 bytes). */
struct kstat {
    u64 st_dev, st_ino, st_nlink;
    u32 st_mode, st_uid, st_gid, pad0;
    u64 st_rdev;
    s64 st_size, st_blksize, st_blocks;
    s64 st_atime, st_atime_nsec, st_mtime, st_mtime_nsec, st_ctime, st_ctime_nsec;
    s64 unused[3];
};
typedef char kstat_size_check[sizeof(struct kstat) == 144 ? 1 : -1];

struct dirent64 {
    u64 d_ino; s64 d_off; unsigned short d_reclen; u8 d_type; char d_name[];
} __attribute__((packed));

struct pollfd { int fd; short events, revents; };
struct timespec { long tv_sec, tv_nsec; };
struct ksigaction { void (*handler)(int); unsigned long flags; void (*restorer)(void); u64 mask; };

#define S_IFMT 0170000
#define S_IFDIR 0040000

/* --- Small helpers --------------------------------------------------------- */

static size_t slen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

static int seq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

/* Copies forwards, so it also moves data down inside one buffer (d below s). Words first: what is left in the link buffer
 * behind a frame is moved here, up to a whole chunk of an upload. */
static void mcopy(void *d, const void *s, size_t n) {
    size_t w = n >= 32 ? n >> 3 : 0;
    n -= w << 3;
    if (w) __asm__ volatile ("rep movsq" : "+D"(d), "+S"(s), "+c"(w) : : "memory");
    char *dd = d; const char *ss = s;
    while (n--) *dd++ = *ss++;
}

static void mzero(void *d, size_t n) {
    size_t w = n >> 3;
    n &= 7;
    __asm__ volatile ("rep stosq" : "+D"(d), "+c"(w) : "a"(0ul) : "memory");
    char *dd = d;
    while (n--) *dd++ = 0;
}

static int mcmp(const void *a, const void *b, size_t n) {
    const u8 *x = a, *y = b;
    for (size_t i = 0; i < n; i++) if (x[i] != y[i]) return x[i] < y[i] ? -1 : 1;
    return 0;
}

static u32 umin(u32 a, u32 b) { return a < b ? a : b; }

static void msleep(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    SYS2(SYS_NANOSLEEP, &ts, 0);
}

static long now_ms(void) {
    struct timespec ts;
    if (SYS2(SYS_CLOCK_GETTIME, 1, &ts) < 0 && SYS2(SYS_CLOCK_GETTIME, 0, &ts) < 0)
        return 0;
    return ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

/* Appends s to a NUL-terminated buffer of capacity cap; false if it did not fit. */
static int cat(char *buf, size_t cap, const char *s) {
    size_t n = slen(buf), m = slen(s);
    if (n + m + 1 > cap) return 0;
    mcopy(buf + n, s, m + 1);
    return 1;
}

static void fmt_u(char *buf, unsigned long v) {
    char t[12]; int i = 0, k = 0;
    do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (i) buf[k++] = t[--i];
    buf[k] = 0;
}

/* --- Audit lines (record/replay) ---------------------------------------------------
 * With "agentd.credit=1" (a recorded session) every request and every finished exec leaves a line on COM1 (the serial console log; /dev/console is the screen), with the
 * guest's nanosecond clock. A replay has no host to talk to, so these lines are what it is compared by: equal lines mean the
 * agent saw the same thing at the same instruction. */
static int audit_on;

static void fmt_u64(char *buf, unsigned long long v) {
    char t[24]; int i = 0, k = 0;
    do { t[i++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (i) buf[k++] = t[--i];
    buf[k] = 0;
}


/* SHA-256, only for the audit lines: a replay checks a step by the hashes of its command and output. */
struct sha { u32 h[8]; u8 buf[64]; u32 fill; unsigned long long len; int init; };

static u32 ror32(u32 x, int n) { return (x >> n) | (x << (32 - n)); }

static void sha_block(struct sha *c, const u8 *p) {
    static const u32 K[64] = {
        0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,
        0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
        0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,
        0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
        0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,
        0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2 };
    u32 w[64], a, b, cc, d, e, f, g, h;
    for (int i = 0; i < 16; i++) w[i] = (u32)p[4*i] << 24 | (u32)p[4*i+1] << 16 | (u32)p[4*i+2] << 8 | p[4*i+3];
    for (int i = 16; i < 64; i++) {
        u32 s0 = ror32(w[i-15], 7) ^ ror32(w[i-15], 18) ^ (w[i-15] >> 3), s1 = ror32(w[i-2], 17) ^ ror32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = c->h[0]; b = c->h[1]; cc = c->h[2]; d = c->h[3]; e = c->h[4]; f = c->h[5]; g = c->h[6]; h = c->h[7];
    for (int i = 0; i < 64; i++) {
        u32 t1 = h + (ror32(e, 6) ^ ror32(e, 11) ^ ror32(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        u32 t2 = (ror32(a, 2) ^ ror32(a, 13) ^ ror32(a, 22)) + ((a & b) ^ (a & cc) ^ (b & cc));
        h = g; g = f; f = e; e = d + t1; d = cc; cc = b; b = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += b; c->h[2] += cc; c->h[3] += d; c->h[4] += e; c->h[5] += f; c->h[6] += g; c->h[7] += h;
}

static void sha_init(struct sha *c) {
    static const u32 I[8] = { 0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19 };
    for (int i = 0; i < 8; i++) c->h[i] = I[i];
    c->fill = 0; c->len = 0; c->init = 1;
}

static void sha_update(struct sha *c, const void *data, size_t n) {
    const u8 *p = data;
    if (!c->init) sha_init(c);
    c->len += n;
    while (n--) { c->buf[c->fill++] = *p++; if (c->fill == 64) { sha_block(c, c->buf); c->fill = 0; } }
}

static void sha_hex(struct sha *c, char out[65]) {
    static const char hx[] = "0123456789abcdef";
    unsigned long long bits;
    u8 pad = 0x80, z = 0, lenb[8];
    if (!c->init) sha_init(c);
    bits = c->len * 8;
    for (int i = 0; i < 8; i++) lenb[i] = (u8)(bits >> (56 - 8 * i));
    sha_update(c, &pad, 1);
    while (c->fill != 56) sha_update(c, &z, 1);
    sha_update(c, lenb, 8);
    for (int i = 0; i < 32; i++) { u8 b = (u8)(c->h[i / 4] >> (24 - 8 * (i % 4))); out[2*i] = hx[b >> 4]; out[2*i+1] = hx[b & 15]; }
    out[64] = 0;
}

static void audit_x(const char *kind, const char *id, const char *a_name, unsigned long long a,
                    const char *b_name, unsigned long long b, const char *extra) {
    static long fd = -2;
    char line[512] = "@@AGENTD ", num[24];
    struct timespec ts;

    if (!audit_on) return;
    if (fd == -2) fd = SYS2(SYS_OPEN, "/dev/ttyS0", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd < 0) return;
    cat(line, sizeof line, kind); cat(line, sizeof line, " id="); cat(line, sizeof line, id);
    if (a_name) { cat(line, sizeof line, " "); cat(line, sizeof line, a_name); cat(line, sizeof line, "="); fmt_u64(num, a); cat(line, sizeof line, num); }
    if (b_name) { cat(line, sizeof line, " "); cat(line, sizeof line, b_name); cat(line, sizeof line, "="); fmt_u64(num, b); cat(line, sizeof line, num); }
    if (extra) cat(line, sizeof line, extra);
    SYS2(SYS_CLOCK_GETTIME, 1, &ts);
    cat(line, sizeof line, " ns="); fmt_u64(num, (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec);
    cat(line, sizeof line, num); cat(line, sizeof line, "\n");
    SYS3(SYS_WRITE, fd, line, slen(line));
}

/* --- Transport -------------------------------------------------------------
 * The link is one bidirectional byte stream, read on fd 0 and written on fd 1.
 * link_open() is the only place that knows what carries it: here a serial port in
 * raw mode. A virtio-vsock transport replaces link_open() (socket, bind, listen,
 * accept, then dup2 onto 0 and 1) and re-runs it when the peer disconnects; the
 * framing and everything above stay as they are.
 */

/* Raw 8N1 mode: no echo, no line editing, no CR/LF translation. */
static void make_raw(int fd) {
    unsigned int t[16] = { 0 };                 /* struct termios, 36 bytes used */
    if (SYS3(SYS_IOCTL, fd, TCGETS, t) < 0) return;
    t[0] = 0;                                   /* c_iflag */
    t[1] = 0;                                   /* c_oflag */
    t[2] = (t[2] & ~0x30u) | 0x30 | 0x80;       /* c_cflag: CS8 | CREAD, keep speed */
    t[3] = 0;                                   /* c_lflag */
    ((u8 *)t)[17 + 6] = 1;                      /* c_cc[VMIN]  (offset 17 + 6) */
    ((u8 *)t)[17 + 5] = 0;                      /* c_cc[VTIME] */
    SYS3(SYS_IOCTL, fd, TCSETS, t);
}

/* The link is a serial device, or "vsock[:PORT]": listen on an AF_VSOCK port and serve one host connection at a time. */
#define AF_VSOCK      40
#define VSOCK_DEFAULT_PORT 1024
#define VMADDR_CID_ANY 0xFFFFFFFFu
#define EINTR_        4

#ifndef CMDLINE_PATH
#define CMDLINE_PATH  "/proc/cmdline"      /* a test on the host names a file of its own */
#endif

static int vsock_lfd = -1;

static void link_use(long fd) {
    make_raw((int)fd);
    SYS2(SYS_DUP2, fd, 0);
    SYS2(SYS_DUP2, fd, 1);
    if (fd > 1) SYS1(SYS_CLOSE, fd);
}

static int vsock_accept(void) {
    long fd;
    while ((fd = SYS4(SYS_ACCEPT4, vsock_lfd, 0, 0, SOCK_CLOEXEC)) == -EINTR_) { }
    if (fd < 0) return -1;
    SYS2(SYS_DUP2, fd, 0);
    SYS2(SYS_DUP2, fd, 1);
    SYS1(SYS_CLOSE, fd);
    return 0;
}

static int vsock_listen(const char *spec) {
    u32 port = VSOCK_DEFAULT_PORT;
    if (spec[0] == ':') for (port = 0, spec++; *spec >= '0' && *spec <= '9'; spec++) port = port * 10 + (u32)(*spec - '0');
    long fd = SYS3(SYS_SOCKET, AF_VSOCK, 1 /* SOCK_STREAM */ | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    struct { unsigned short family, reserved; u32 port, cid; u8 zero[4]; } sa = { AF_VSOCK, 0, port, VMADDR_CID_ANY, { 0 } };
    if (SYS3(SYS_BIND, fd, &sa, sizeof sa) < 0 || SYS2(SYS_LISTEN, fd, 1) < 0) { SYS1(SYS_CLOSE, fd); return -1; }
    vsock_lfd = (int)fd;
    return vsock_accept();
}

/* "agentd.link=" from the kernel command line, or NULL. */
static const char *cmdline_link(char *buf, size_t cap) {
    static const char key[] = "agentd.link=";
    long fd = SYS2(SYS_OPEN, CMDLINE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    long n = SYS3(SYS_READ, fd, buf, cap - 1);
    SYS1(SYS_CLOSE, fd);
    if (n <= 0) return NULL;
    buf[n] = 0;
    for (long i = 0; i + 12 <= n; i++) {
        if (i && buf[i - 1] != ' ') continue;
        size_t k = 0;
        while (key[k] && buf[i + (long)k] == key[k]) k++;
        if (key[k]) continue;
        char *v = buf + i + 12, *e = v;
        while (*e && *e != ' ' && *e != '\n') e++;
        *e = 0;
        return v;
    }
    return NULL;
}

/* Under QEMU record/replay the serial port is fed without regard to its 16-byte FIFO, so the host must not send more than
 * the guest has taken. "agentd.credit=1" makes agentd say how many bytes each read of the link took (an "rx" event), which
 * the host counts before it sends the next piece: flow control that does not depend on timing. */
static int rx_credit;

static int cmdline_has(const char *word) {
    char buf[512];
    long fd = SYS2(SYS_OPEN, CMDLINE_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    long n = SYS3(SYS_READ, fd, buf, sizeof buf - 1);
    SYS1(SYS_CLOSE, fd);
    if (n <= 0) return 0;
    buf[n] = 0;
    size_t wl = slen(word);
    for (long i = 0; i + (long)wl <= n; i++) {
        if (i && buf[i - 1] != ' ') continue;
        size_t k = 0;
        while (k < wl && buf[i + (long)k] == word[k]) k++;
        if (k == wl && (!buf[i + (long)wl] || buf[i + (long)wl] == ' ' || buf[i + (long)wl] == '\n')) return 1;
    }
    return 0;
}

static int link_open(const char *dev) {
    char cl[512];
    rx_credit = cmdline_has("agentd.credit=1");
    audit_on = rx_credit;
    int named = dev != NULL;                    /* argv names the link: use that one or fail */
    if (!dev) dev = cmdline_link(cl, sizeof cl);
    if (dev && dev[0] == 'v' && dev[1] == 's' && dev[2] == 'o' && dev[3] == 'c' && dev[4] == 'k' && (!dev[5] || dev[5] == ':')) {
        if (vsock_listen(dev + 5) == 0) return 0;
        dev = NULL;                             /* no vsock device: fall back to the serial link */
    }
    long fd = SYS2(SYS_OPEN, dev ? dev : "/dev/ttyS1", O_RDWR | O_NOCTTY);
    /* "agentd.link=/dev/hvc0" on a guest without that device (no virtio console, or a kernel without the driver): the
     * serial port is always there and the host listens on it too. */
    if (fd < 0 && dev && !named) fd = SYS2(SYS_OPEN, "/dev/ttyS1", O_RDWR | O_NOCTTY);
    if (fd < 0) return -1;
    link_use(fd);
    return 0;
}

/* Writes everything; the serial driver may accept less than asked or nothing while its ring is full.
 * SIGCHLD interrupts a write that is blocked on a full tty (EINTR, nothing written): retry, or the frame is lost. */
static long write_all(int fd, const char *p, size_t n) {
    int stalls = 0;
    while (n) {
        long w = SYS3(SYS_WRITE, fd, p, n);
        if (w == -EINTR_) continue;
        if (w < 0) return w;
        if (w == 0) {
            if (++stalls > 5000) return -5;      /* EIO: the peer stopped draining */
            msleep(1);
            continue;
        }
        stalls = 0;
        p += w; n -= (size_t)w;
    }
    return 0;
}

/* --- Frame builder ----------------------------------------------------------
 * A frame is a u32 little-endian length followed by that many bytes of JSON. Responses
 * are built in out[] after a 4-byte gap for the length.
 */

#define MAX_FRAME   (256 * 1024)
#define OUT_CAP     (MAX_FRAME + 4)
#define OUT_RESERVE 512            /* room kept for the closing fields */

static char out[OUT_CAP];
static size_t olen;
static int ofull;

static void put(char c) {
    if (olen < OUT_CAP) out[olen++] = c; else ofull = 1;
}

static void puts_(const char *s) { while (*s) put(*s++); }

static void put_num(long v) {
    char t[24]; int i = 0;
    unsigned long u = v < 0 ? -(unsigned long)v : (unsigned long)v;
    if (v < 0) put('-');
    do { t[i++] = (char)('0' + u % 10); u /= 10; } while (u);
    while (i) put(t[--i]);
}

static void put_bool(int v) { puts_(v ? "true" : "false"); }

/* Length of the valid UTF-8 sequence at s (at most n bytes are readable), or 0. */
static size_t utf8_len(const u8 *s, size_t n) {
    u8 c = s[0];
    size_t len = c >= 0xC2 && c <= 0xDF ? 2 : c >= 0xE0 && c <= 0xEF ? 3 : c >= 0xF0 && c <= 0xF4 ? 4 : 0;
    if (!len || len > n) return 0;
    for (size_t i = 1; i < len; i++)
        if ((s[i] & 0xC0) != 0x80) return 0;
    if ((c == 0xE0 && s[1] < 0xA0) || (c == 0xED && s[1] > 0x9F) ||
        (c == 0xF0 && s[1] < 0x90) || (c == 0xF4 && s[1] > 0x8F)) return 0;
    return len;
}

/* Escape n bytes as the inside of a JSON string; invalid UTF-8 becomes U+FFFD. False if clipped for space. Eight bytes at a
 * time while they stand for themselves (printable ASCII but the quote and the backslash): the output of a command goes
 * through here, and a character at a time it cost more than starting the command. */
static int put_jstr(const char *s, size_t n) {
    typedef u64 __attribute__((may_alias, aligned(1))) word;
    static const char hex[] = "0123456789abcdef";
    const u64 ones = 0x0101010101010101ull, highs = 0x8080808080808080ull;
    for (size_t i = 0; i < n; i++) {
        if (olen + 8 + OUT_RESERVE > OUT_CAP) return 0;
        if (i + 8 <= n) {
            u64 v = *(const word *)(s + i), q = v ^ ones * '"', b = v ^ ones * '\\';
            u64 stop = (v | ((v - ones * 0x20) & ~v) | ((q - ones) & ~q) | ((b - ones) & ~b)) & highs;
            size_t k = stop ? (size_t)__builtin_ctzll(stop) >> 3 : 8;      /* the lowest mark is exact, others may not be */
            *(word *)(out + olen) = v;
            olen += k; i += k;
            if (k == 8) { i--; continue; }
        }
        u8 c = (u8)s[i];
        if (c >= 0x80) {
            size_t len = utf8_len((const u8 *)s + i, n - i);
            if (!len) puts_("\\ufffd");
            for (size_t k = 0; k < len; k++) put(s[i + k]);
            if (len) i += len - 1;
            continue;
        }
        char e = c == '\n' ? 'n' : c == '"' || c == '\\' ? (char)c : c == '\t' ? 't' : c == '\r' ? 'r' : 0;
        if (e) { out[olen] = '\\'; out[olen + 1] = e; olen += 2; }
        else if (c < 0x20) { puts_("\\u00"); put(hex[c >> 4]); put(hex[c & 15]); }
        else out[olen++] = (char)c;
    }
    return 1;
}

/* Straight into the output buffer, one capacity test for the whole run (put() per character, with its test, was most
 * of fs.read's cost inside the guest). What does not fit marks the response too large, as put() would. */
static void put_b64(const u8 *s, size_t n) {
    static const char t[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t need = (n + 2) / 3 * 4, i = 0;
    char *o;

    if (need > OUT_CAP - olen) { olen = OUT_CAP; ofull = 1; return; }
    o = out + olen;
    for (; i + 3 <= n; i += 3, o += 4) {
        u32 v = (u32)s[i] << 16 | (u32)s[i + 1] << 8 | s[i + 2];
        o[0] = t[v >> 18]; o[1] = t[(v >> 12) & 63]; o[2] = t[(v >> 6) & 63]; o[3] = t[v & 63];
    }
    if (i < n) {
        u32 v = (u32)s[i] << 16 | (i + 1 < n ? (u32)s[i + 1] << 8 : 0);
        o[0] = t[v >> 18]; o[1] = t[(v >> 12) & 63];
        o[2] = i + 1 < n ? t[(v >> 6) & 63] : '=';
        o[3] = '=';
    }
    olen += need;
}

/* Decodes in place; returns the byte count or -1 on malformed input. '=', spaces and line ends are skipped wherever they
 * stand. A table gives each byte its 6-bit value; four characters at a time while all four are digits (an upload chunk
 * is 128 KiB of them, and the chain of range tests this replaces was the largest cost of fs.write inside the guest). */
#define B64_SKIP 64
#define B64_BAD  65
static u8 b64_val[256];

static void b64_init(void) {
    static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int i = 0; i < 256; i++) b64_val[i] = B64_BAD;
    for (int i = 0; i < 64; i++) b64_val[(u8)digits[i]] = (u8)i;
    b64_val['='] = b64_val['\n'] = b64_val['\r'] = b64_val[' '] = B64_SKIP;
}

static long b64_decode(char *s, size_t n) {
    const u8 *in = (const u8 *)s;
    size_t o = 0, i = 0; u32 acc = 0; int bits = 0;
    if (!b64_val['A' + 1]) b64_init();
    for (;;) {
        while (bits == 0 && i + 4 <= n) {                   /* whole groups: 4 digits make 3 bytes */
            u32 a = b64_val[in[i]], b = b64_val[in[i + 1]], c = b64_val[in[i + 2]], d = b64_val[in[i + 3]];
            if ((a | b | c | d) & ~63u) break;
            u32 v = a << 18 | b << 12 | c << 6 | d;
            s[o] = (char)(v >> 16); s[o + 1] = (char)(v >> 8); s[o + 2] = (char)v;
            o += 3; i += 4;
        }
        if (i >= n) break;
        u32 v = b64_val[in[i++]];                           /* one character: a skipped one, the tail, or a bad one */
        if (v == B64_SKIP) continue;
        if (v == B64_BAD) return -1;
        acc = (acc << 6) | v; bits += 6;
        if (bits >= 8) { bits -= 8; s[o++] = (char)(acc >> bits); }
    }
    return (long)o;
}

static void put_kv_str(const char *k, const char *v, size_t n) {
    puts_(",\""); puts_(k); puts_("\":\""); put_jstr(v, n); put('"');
}

static void put_kv_num(const char *k, long v) {
    puts_(",\""); puts_(k); puts_("\":"); put_num(v);
}

static void put_kv_bool(const char *k, int v) {
    puts_(",\""); puts_(k); puts_("\":"); put_bool(v);
}

/* Fills in the length of the frame at f (n bytes with the four of the length) and writes it. */
static void send_frame(char *f, size_t n) {
    u32 len = (u32)(n - 4);
    f[0] = (char)len; f[1] = (char)(len >> 8); f[2] = (char)(len >> 16); f[3] = (char)(len >> 24);
    write_all(1, f, n);
}

static void send_out(void) {
    if (ofull) {
        static const char big[] =
            "{\"id\":null,\"ok\":false,\"error\":{\"code\":\"too_large\",\"message\":\"response too large\"}}";
        olen = 4; mcopy(out + 4, big, sizeof big - 1); olen += sizeof big - 1; ofull = 0;
    }
    send_frame(out, olen);
}

/* --- JSON request parser --------------------------------------------------- */

#define MAX_ENV 512

struct req {
    char id[24];                   /* raw JSON token echoed back */
    long idnum;                    /* the id if it is an integer, else -1 */
    const char *op, *cmd, *cwd, *path, *stream, *data;
    size_t data_len;
    long offset, limit, timeout_ms, mode, head, tail, spill_max, job_id, target, sig,
         mem_mb, nproc, cpu_s, raw;
    int append, more, parents, recursive, raw_reply;
    int nenv;
    char *env[MAX_ENV];            /* NAME=value; the last field: parse_req clears what is before it */
};

enum { K_STR, K_INT, K_BOOL, K_DATA, K_ENV };

#define F(name, kind, field) { name, kind, offsetof(struct req, field) }
static const struct { const char *key; int kind; size_t off; } fields[] = {
    F("op", K_STR, op), F("cmd", K_STR, cmd), F("cwd", K_STR, cwd), F("path", K_STR, path),
    F("stream", K_STR, stream), F("data", K_DATA, data), F("env", K_ENV, env),
    F("offset", K_INT, offset), F("limit", K_INT, limit), F("timeout_ms", K_INT, timeout_ms),
    F("mode", K_INT, mode), F("head", K_INT, head), F("tail", K_INT, tail),
    F("spill_max", K_INT, spill_max), F("job_id", K_INT, job_id), F("target", K_INT, target),
    F("sig", K_INT, sig), F("mem_mb", K_INT, mem_mb), F("nproc", K_INT, nproc),
    F("cpu_s", K_INT, cpu_s), F("raw", K_INT, raw),
    F("append", K_BOOL, append), F("more", K_BOOL, more), F("parents", K_BOOL, parents),
    F("recursive", K_BOOL, recursive), F("raw_reply", K_BOOL, raw_reply),
};
#undef F

/* True if s holds no quote, backslash or control character and is valid UTF-8, so it can be echoed as is. */
static int plain_string(const u8 *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '"' || s[i] == '\\' || s[i] < 0x20) return 0;
        if (s[i] >= 0x80) {
            size_t len = utf8_len(s + i, n - i);
            if (!len) return 0;
            i += len - 1;
        }
    }
    return 1;
}

/* True if s is exactly a JSON number, true, false or null. */
static int json_scalar(const char *s, size_t n) {
    size_t i = 0;
    static const char *const lits[] = { "null", "true", "false" };
    for (int k = 0; k < 3; k++) {
        size_t m = slen(lits[k]);
        if (m == n) {
            size_t j = 0;
            while (j < n && s[j] == lits[k][j]) j++;
            if (j == n) return 1;
        }
    }
    if (i < n && s[i] == '-') i++;
    if (i < n && s[i] == '0') i++;
    else if (i < n && s[i] >= '1' && s[i] <= '9') while (i < n && s[i] >= '0' && s[i] <= '9') i++;
    else return 0;
    if (i < n && s[i] == '.') {
        size_t d = ++i;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        if (i == d) return 0;
    }
    if (i < n && (s[i] == 'e' || s[i] == 'E')) {
        i++;
        if (i < n && (s[i] == '+' || s[i] == '-')) i++;
        size_t d = i;
        while (i < n && s[i] >= '0' && s[i] <= '9') i++;
        if (i == d) return 0;
    }
    return i == n;
}

static void skip_ws(char **p) {
    while (**p == ' ' || **p == '\t' || **p == '\r' || **p == '\n') (*p)++;
}

static int hexv(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int hex4(const char *p) {
    int v = 0;
    for (int i = 0; i < 4; i++) {
        int h = hexv(p[i]);
        if (h < 0) return -1;
        v = v * 16 + h;
    }
    return v;
}

/*
 * Parses a string at *p (on the opening quote), decoding escapes in place.
 * The result is never longer than the source, so it cannot overrun.
 * Returns the NUL-terminated start (length in *len) or NULL on a syntax error.
 */
/* The first '"', '\\' or NUL at or after s. Eight bytes at a time from an aligned address (an aligned load never crosses
 * into the next page, so reading past the NUL inside the word is harmless): a file chunk is 128 KiB of base64 without a
 * single escape, and the byte loop that copied it onto itself was the largest cost of fs.write inside the guest. */
static char *plain_end(char *s) {
    typedef u64 __attribute__((may_alias)) word;
    const u64 ones = 0x0101010101010101ull, highs = 0x8080808080808080ull, quotes = ones * '"', slashes = ones * '\\';

    while (((unsigned long)s & 7) && *s && *s != '"' && *s != '\\') s++;
    if (((unsigned long)s & 7) == 0) {
        for (;;) {
            u64 v = *(const word *)s, q = v ^ quotes, b = v ^ slashes;
            if ((((v - ones) & ~v) | ((q - ones) & ~q) | ((b - ones) & ~b)) & highs) break;
            s += 8;
        }
        while (*s && *s != '"' && *s != '\\') s++;
    }
    return s;
}

static char *parse_str(char **p, size_t *len) {
    char *s = plain_end(*p + 1), *w = s, *start = *p + 1;  /* up to the first escape nothing moves */
    while (*s && *s != '"') {
        if (*s != '\\') { *w++ = *s++; continue; }
        s++;
        switch (*s) {
        case 'n': *w++ = '\n'; s++; break;
        case 't': *w++ = '\t'; s++; break;
        case 'r': *w++ = '\r'; s++; break;
        case 'b': *w++ = '\b'; s++; break;
        case 'f': *w++ = '\f'; s++; break;
        case '/': case '\\': case '"': *w++ = *s++; break;
        case 'u': {
            int cp = hex4(s + 1);
            if (cp < 0) return NULL;
            s += 5;
            if (cp >= 0xD800 && cp < 0xDC00 && s[0] == '\\' && s[1] == 'u') {
                int lo = hex4(s + 2);
                if (lo >= 0xDC00 && lo < 0xE000) {
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                    s += 6;
                }
            }
            if (cp < 0x80) *w++ = (char)cp;
            else if (cp < 0x800) {
                *w++ = (char)(0xC0 | cp >> 6); *w++ = (char)(0x80 | (cp & 63));
            } else if (cp < 0x10000) {
                *w++ = (char)(0xE0 | cp >> 12);
                *w++ = (char)(0x80 | ((cp >> 6) & 63));
                *w++ = (char)(0x80 | (cp & 63));
            } else {
                *w++ = (char)(0xF0 | cp >> 18);
                *w++ = (char)(0x80 | ((cp >> 12) & 63));
                *w++ = (char)(0x80 | ((cp >> 6) & 63));
                *w++ = (char)(0x80 | (cp & 63));
            }
            break;
        }
        default: return NULL;
        }
    }
    if (*s != '"') return NULL;
    *len = (size_t)(w - start);
    *w = 0;
    *p = s + 1;
    return start;
}

static int skip_value(char **p, int depth) {
    skip_ws(p);
    char c = **p;
    if (depth > 8 || !c) return -1;
    if (c == '"') { size_t n; return parse_str(p, &n) ? 0 : -1; }
    if (c == '{' || c == '[') {
        char close = c == '{' ? '}' : ']';
        (*p)++; skip_ws(p);
        if (**p == close) { (*p)++; return 0; }
        for (;;) {
            if (c == '{') {
                size_t n; skip_ws(p);
                if (**p != '"' || !parse_str(p, &n)) return -1;
                skip_ws(p);
                if (*(*p)++ != ':') return -1;
            }
            if (skip_value(p, depth + 1) < 0) return -1;
            skip_ws(p);
            if (**p == ',') { (*p)++; continue; }
            if (**p == close) { (*p)++; return 0; }
            return -1;
        }
    }
    while (**p && **p != ',' && **p != '}' && **p != ']' && **p != ' ' &&
           **p != '\t' && **p != '\r' && **p != '\n')
        (*p)++;
    return 0;
}

/* Reads an integer in [-2^31+1, 2^31-1]; 0 on success, -1 if it is not one or does not fit. */
static int parse_int(char **p, long *res) {
    int neg = 0, digits = 0;
    u64 v = 0;
    if (**p == '-') { neg = 1; (*p)++; }
    while (**p >= '0' && **p <= '9') {
        v = v * 10 + (u64)(**p - '0');
        if (v > 0x7fffffffULL) return -1;
        digits++; (*p)++;
    }
    if (!digits) return -1;
    if (**p == '.') {                           /* 3.0 is fine, 3.5 is not */
        (*p)++;
        while (**p == '0') (*p)++;
    }
    if (**p && **p != ',' && **p != '}' && **p != ' ' && **p != '\t' && **p != '\r' && **p != '\n') return -1;
    *res = neg ? -(long)v : (long)v;
    return 0;
}

static const char *parse_err = "malformed JSON";

/* "env": {"NAME":"value", ...}; values must be strings. Each pair becomes NAME=value where it stands in the frame: the quotes and the
 * colon between the two leave room for that. */
static int parse_env(char **p, struct req *r) {
    size_t n;
    if (**p != '{') return skip_value(p, 0);
    (*p)++; skip_ws(p);
    if (**p == '}') { (*p)++; return 0; }
    for (;;) {
        char *k, *v;
        skip_ws(p);
        if (**p != '"' || !(k = parse_str(p, &n))) return -1;
        skip_ws(p);
        if (*(*p)++ != ':') return -1;
        skip_ws(p);
        if (**p != '"' || !(v = parse_str(p, &n))) return -1;
        if (!*k) { parse_err = "env has an entry without a name"; return -1; }
        if (r->nenv == MAX_ENV) { parse_err = "env has too many entries (env_max in hello)"; return -1; }
        r->env[r->nenv++] = k;
        k += slen(k);
        *k = '=';
        mcopy(k + 1, v, slen(v) + 1);
        skip_ws(p);
        if (**p == ',') { (*p)++; continue; }
        if (**p == '}') { (*p)++; return 0; }
        return -1;
    }
}

/* line: a frame's body of len bytes, a NUL behind it. */
static int parse_req(char *line, size_t len, struct req *r) {
    char *p = line;
    mzero(r, offsetof(struct req, env));
    mcopy(r->id, "null", 5);
    r->idnum = -1;
    for (size_t i = 0; i < sizeof fields / sizeof fields[0]; i++)
        if (fields[i].kind == K_INT) *(long *)((char *)r + fields[i].off) = -1;
    parse_err = "malformed JSON";

    skip_ws(&p);
    if (*p++ != '{') return -1;
    skip_ws(&p);
    if (*p == '}') return 0;
    for (;;) {
        size_t klen, vlen;
        char *key, *val;
        skip_ws(&p);
        if (*p != '"' || !(key = parse_str(&p, &klen))) return -1;
        skip_ws(&p);
        if (*p++ != ':') return -1;
        skip_ws(&p);

        size_t f = 0;
        while (f < sizeof fields / sizeof fields[0] && !seq(key, fields[f].key)) f++;
        if (seq(key, "id")) {
            char *b = p;
            if (*p == '"') {
                char *v = parse_str(&p, &vlen);
                if (!v) return -1;
                if (vlen < sizeof r->id - 2 && plain_string((const u8 *)v, vlen)) {
                    r->id[0] = '"'; mcopy(r->id + 1, v, vlen);
                    r->id[vlen + 1] = '"'; r->id[vlen + 2] = 0;
                }
            } else {
                if (skip_value(&p, 0) < 0) return -1;
                if (p - b < (long)sizeof r->id && json_scalar(b, (size_t)(p - b))) {
                    mcopy(r->id, b, (size_t)(p - b));
                    r->id[p - b] = 0;
                    char *q = r->id;
                    if (parse_int(&q, &r->idnum) < 0) r->idnum = -1;
                }
            }
        } else if (f == sizeof fields / sizeof fields[0]) {
            if (skip_value(&p, 0) < 0) return -1;
        } else if (fields[f].kind == K_ENV) {
            if (parse_env(&p, r) < 0) return -1;
        } else if (fields[f].kind == K_INT) {
            if (parse_int(&p, (long *)((char *)r + fields[f].off)) < 0) {
                parse_err = "number out of range or not an integer";
                return -1;
            }
        } else if (fields[f].kind == K_BOOL) {
            *(int *)((char *)r + fields[f].off) = *p == 't';
            if (skip_value(&p, 0) < 0) return -1;
        } else if (*p != '"') {
            if (skip_value(&p, 0) < 0) return -1;
        } else {
            if (!(val = parse_str(&p, &vlen))) return -1;
            *(const char **)((char *)r + fields[f].off) = val;
            if (fields[f].kind == K_DATA) r->data_len = vlen;
        }

        skip_ws(&p);
        if (*p == ',') { p++; continue; }
        if (*p != '}') return -1;
        if (r->raw < 0) return 0;
        /* "raw": n - the data are the n bytes behind the object and a NUL, as they are: no base64 to make, carry and undo */
        size_t at = (size_t)(p + 2 - line);
        if (r->data || at > len || p[1] || len - at != (size_t)r->raw) { parse_err = "raw does not match the frame"; return -1; }
        r->data = p + 2;
        r->data_len = (size_t)r->raw;
        return 0;
    }
}

/* --- Responses ------------------------------------------------------------- */

static void begin(const struct req *r) {
    olen = 4; ofull = 0;
    puts_("{\"id\":"); puts_(r->id);
}

static int last_ok;                  /* the outcome of the response begun last (for audit lines) */

static void ok_begin(const struct req *r) { last_ok = 1; begin(r); puts_(",\"ok\":true"); }

static void event_begin(const char *name) {
    olen = 4; ofull = 0;
    puts_("{\"event\":\""); puts_(name); put('"');
}

static const struct { int num; const char *name, *text; } errnos[] = {
    { 1, "EPERM", "Operation not permitted" }, { 2, "ENOENT", "No such file or directory" },
    { 3, "ESRCH", "No such process" }, { 4, "EINTR", "Interrupted system call" },
    { 5, "EIO", "Input/output error" }, { 9, "EBADF", "Bad file descriptor" },
    { 11, "EAGAIN", "Resource temporarily unavailable" }, { 12, "ENOMEM", "Out of memory" },
    { 13, "EACCES", "Permission denied" }, { 14, "EFAULT", "Bad address" },
    { 16, "EBUSY", "Device or resource busy" }, { 17, "EEXIST", "File exists" },
    { 19, "ENODEV", "No such device" }, { 20, "ENOTDIR", "Not a directory" },
    { 21, "EISDIR", "Is a directory" }, { 22, "EINVAL", "Invalid argument" },
    { 23, "ENFILE", "Too many open files in system" }, { 24, "EMFILE", "Too many open files" },
    { 27, "EFBIG", "File too large" }, { 28, "ENOSPC", "No space left on device" },
    { 29, "ESPIPE", "Illegal seek" }, { 30, "EROFS", "Read-only file system" },
    { 32, "EPIPE", "Broken pipe" }, { 36, "ENAMETOOLONG", "File name too long" },
    { 38, "ENOSYS", "Function not implemented" }, { 39, "ENOTEMPTY", "Directory not empty" },
};

/*
 * Error response. err < 0 is a negative errno: the code is its name and its text is appended to
 * msg. With err == 0, code names a protocol-level problem (bad_request, unknown_op, ...).
 */
static void fail(const struct req *r, const char *code, const char *msg, long err) {
    const char *name = code, *text = NULL;
    last_ok = 0;
    begin(r);
    puts_(",\"ok\":false,\"error\":{\"code\":\"");
    if (err < 0)
        for (size_t i = 0; i < sizeof errnos / sizeof errnos[0]; i++)
            if (errnos[i].num == -err) { name = errnos[i].name; text = errnos[i].text; }
    puts_(name ? name : "EIO");
    puts_("\",\"message\":\""); put_jstr(msg, slen(msg));
    if (text) { puts_(": "); put_jstr(text, slen(text)); }
    put('"');
    if (err < 0) { puts_(",\"errno\":"); put_num(-err); }
    puts_("}}");
    send_out();
}

static void bad(const struct req *r, const char *msg) { fail(r, "bad_request", msg, 0); }

/* --- Memory ---------------------------------------------------------------- */

static char *xalloc(size_t n) {
    long p = anon_map(n);
    return p < 0 && p > -4096 ? NULL : (char *)p;
}

static void xfree(char *p, size_t n) {
    if (p) SYS2(SYS_MUNMAP, p, n);
}

/* --- Settings -------------------------------------------------------------- */

#define SPILL_DIR_DEFAULT "/tmp/agentd"
#define MAX_JOBS        32
#define MAX_EXEC        6              /* running exec calls: each holds 2 pipes and up to 2 spill files */
#define KEEP_SPILLS     32             /* spill files of the newest exec calls that are kept */
#define EXEC_TIMEOUT_MS 120000
#define MAX_TIMEOUT_MS  3600000
#define HEAD_DEFAULT    2000
#define TAIL_DEFAULT    6000
#define KEEP_MAX        (128 * 1024)   /* head + tail per stream */
#define SPILL_DEFAULT   (4 * 1024 * 1024)
#define SPILL_LIMIT     (16 * 1024 * 1024)
#define FRAME_TIMEOUT_MS 1000
#define RESYNC_QUIET_MS  50
#define FS_CHUNK        (96 * 1024)

static const char *spill_dir = SPILL_DIR_DEFAULT;

/* --- Jobs -------------------------------------------------------------------
 * One table holds exec calls (output captured through pipes, answered when the
 * command ends) and spawned jobs (output goes straight to files, polled later).
 */

enum { J_FREE, J_RUN, J_DONE };
enum { KILL_NONE, KILL_TIMEOUT, KILL_CANCEL, KILL_SIGNAL };

struct stream {
    int fd;                     /* read end of the pipe, -1 once closed */
    u32 total;                  /* bytes seen */
    u32 H, T;                   /* head and tail capacity */
    char *head, *tail;
    int spill;                  /* spill file fd, -1 if none */
    u32 spilled;                /* bytes written to it */
    int spill_cut, spill_err;   /* spill_max reached / write or open failed */
    char path[48];
    struct sha sha;             /* of everything it carried, when audit lines are on */
};

struct job {
    int state, exec;            /* exec: answered with a response; otherwise a spawned job */
    long id, pid, exec_n;
    long start_ms, end_ms, deadline_ms;
    char req_id[24];
    long reqnum;                /* numeric request id, for cancel; -1 otherwise */
    int kill_reason, status, limited;
    u32 hits;                   /* RL_* bit mask read from /proc before the zombie was reaped */
    u32 spill_max;
    char cwd[96], cmd[96], paths[2][48];
    char cmd_sha[65];           /* audit lines only */
    struct stream s[2];
    char *buf; size_t buf_size;
};

static struct job jobs[MAX_JOBS];
static long next_job_id = 1, next_exec_n = 1;

static struct job *job_find(long id) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].state != J_FREE && jobs[i].id == id) return &jobs[i];
    return NULL;
}

static void job_files_remove(struct job *j) {
    if (!j->exec) {
        SYS1(SYS_UNLINK, j->paths[0]);
        SYS1(SYS_UNLINK, j->paths[1]);
    }
}

/* A free slot; if the table is full the oldest finished spawned job makes room. */
static struct job *job_alloc(void) {
    struct job *old = NULL;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].state == J_FREE) { old = &jobs[i]; break; }
        if (jobs[i].state == J_DONE && (!old || jobs[i].end_ms < old->end_ms)) old = &jobs[i];
    }
    if (!old) return NULL;
    if (old->state == J_DONE) job_files_remove(old);
    mzero(old, sizeof *old);
    return old;
}

static int running_execs(void) {
    int n = 0;
    for (int i = 0; i < MAX_JOBS; i++) n += jobs[i].state == J_RUN && jobs[i].exec;
    return n;
}

/* --- Output capture for exec ------------------------------------------------
 * Each stream keeps the first H bytes and the last T bytes. Once more than H + T
 * bytes have been seen the whole output is also written to a spill file, so the
 * client can read the part in the middle with fs.read.
 */

static void make_spill_path(char *dst, size_t cap, const char *prefix, long n, const char *suffix) {
    char num[12];
    fmt_u(num, (unsigned long)n);
    dst[0] = 0;
    cat(dst, cap, spill_dir); cat(dst, cap, "/"); cat(dst, cap, prefix);
    cat(dst, cap, num); cat(dst, cap, suffix);
}

static void spill_write(struct stream *s, const char *p, u32 n, u32 cap) {
    if (s->spill < 0 || s->spill_err) return;
    if (s->spilled + n > cap) { n = cap > s->spilled ? cap - s->spilled : 0; s->spill_cut = 1; }
    if (n && write_all(s->spill, p, n) < 0) { s->spill_err = 1; return; }
    s->spilled += n;
}

static void spill_start(struct job *j, struct stream *s, const char *suffix) {
    char old[48];
    if (j->exec_n > KEEP_SPILLS) {                   /* keep the disk from filling up over a long session */
        make_spill_path(old, sizeof old, "x", j->exec_n - KEEP_SPILLS, ".stdout"); SYS1(SYS_UNLINK, old);
        make_spill_path(old, sizeof old, "x", j->exec_n - KEEP_SPILLS, ".stderr"); SYS1(SYS_UNLINK, old);
    }
    make_spill_path(s->path, sizeof s->path, "x", j->exec_n, suffix);
    long fd = SYS3(SYS_OPEN, s->path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) { s->spill_err = 1; return; }
    s->spill = (int)fd;
    u32 hlen = umin(s->total, s->H), tlen = s->total - hlen;     /* the ring has not wrapped yet */
    spill_write(s, s->head, hlen, j->spill_max);
    spill_write(s, s->tail, tlen, j->spill_max);
}

static void stream_add(struct job *j, struct stream *s, const char *p, u32 n) {
    if (audit_on) sha_update(&s->sha, p, n);
    if (s->spill < 0 && !s->spill_err && s->total + n > s->H + s->T)
        spill_start(j, s, s == &j->s[0] ? ".stdout" : ".stderr");
    spill_write(s, p, n, j->spill_max);

    u32 i = 0;
    if (s->total < s->H) {
        i = umin(n, s->H - s->total);
        mcopy(s->head + s->total, p, i);
    }
    if (s->T) {
        u32 tail_total = s->total + i - umin(s->total + i, s->H);   /* bytes ever put into the ring */
        while (i < n) {
            u32 pos = tail_total % s->T, k = umin(n - i, s->T - pos);
            mcopy(s->tail + pos, p + i, k);
            tail_total += k; i += k;
        }
    }
    s->total += n;
}

/* Length of s[0..n) without a trailing incomplete UTF-8 sequence. */
static size_t utf8_trim_end(const char *s, size_t n) {
    for (size_t k = 1; k <= 3 && k <= n; k++) {
        u8 c = (u8)s[n - k];
        if ((c & 0xC0) == 0x80) continue;
        size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
        return need > k ? n - k : n;
    }
    return n;
}

static char text_buf[KEEP_MAX + 256];

/* Emits "name":{text, bytes_total, bytes_returned, truncated, path}. */
static void put_stream(const char *name, struct stream *s) {
    u32 hlen = umin(s->total, s->H);
    u32 tail_total = s->total - hlen, tlen = umin(tail_total, s->T);
    u32 omitted = tail_total - tlen;
    size_t n = 0, returned;

    if (omitted) hlen = (u32)utf8_trim_end(s->head, hlen);
    mcopy(text_buf, s->head, hlen);
    n = hlen;
    if (omitted) {
        char num[12], marker[80] = "\n[... ";
        fmt_u(num, omitted);
        cat(marker, sizeof marker, num); cat(marker, sizeof marker, " bytes omitted ...]\n");
        mcopy(text_buf + n, marker, slen(marker)); n += slen(marker);
    }
    u32 start = tail_total - tlen;                       /* ring index of the first tail byte to show */
    u32 skip = 0;
    for (u32 k = 0; omitted && k < tlen && k < 3; k++) {  /* do not start in the middle of a character */
        if ((((u8)s->tail[(start + k) % s->T]) & 0xC0) != 0x80) break;
        skip++;
    }
    if (tlen > skip) {                                   /* the ring in order: up to its end, then from its beginning */
        u32 from = (start + skip) % s->T, k = umin(tlen - skip, s->T - from);
        mcopy(text_buf + n, s->tail + from, k);
        mcopy(text_buf + n + k, s->tail, tlen - skip - k);
        n += tlen - skip;
    }
    returned = hlen + (tlen - skip);

    puts_(",\""); puts_(name); puts_("\":{\"text\":\"");
    put_jstr(text_buf, n);
    puts_("\",\"bytes_total\":"); put_num(s->total);
    puts_(",\"bytes_returned\":"); put_num((long)returned);
    puts_(",\"truncated\":"); put_bool(omitted != 0);
    if (s->spill >= 0 || s->spilled) {
        puts_(",\"path\":\""); put_jstr(s->path, slen(s->path)); put('"');
        if (s->spill_cut) puts_(",\"spill_truncated\":true");
    }
    if (s->spill_err) puts_(",\"spill_error\":true");
    put('}');
}

/* Opens a regular file for reading without blocking on the way: a FIFO or a device another user put at the path would stop
 * agentd in open() or read(). O_NONBLOCK only for the open; anything but a regular file is refused (-EINVAL). */
static long open_regular(const char *path, int flags, struct kstat *st) {
    long fd = SYS2(SYS_OPEN, path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | flags);
    if (fd < 0) return fd;
    long rc = SYS2(SYS_FSTAT, fd, st);
    if (rc == 0 && (st->st_mode & 0170000) != 0100000) rc = -22;
    if (rc == 0) rc = SYS3(SYS_FCNTL, fd, F_SETFL, 0);
    if (rc < 0) { SYS1(SYS_CLOSE, fd); return rc; }
    return fd;
}

/* --- Starting commands --------------------------------------------------------- */

static const char *const default_env[] = {
    "PATH=/bin:/sbin:/usr/bin:/usr/sbin", "HOME=/root", "TERM=dumb", "PAGER=cat", "EDITOR=true",
    "CI=1", "GIT_TERMINAL_PROMPT=0",
};
#define NDEFAULT_ENV ((int)(sizeof default_env / sizeof default_env[0]))

/* The environment for execve: the defaults, overridden or extended by the request. */
static void build_env(const struct req *r, char **envp) {
    int n = 0;
    for (int i = 0; i < NDEFAULT_ENV; i++) envp[n++] = (char *)default_env[i];
    for (int i = 0; i < r->nenv; i++) {
        char *e = r->env[i];
        int k = 0;
        for (; k < n; k++) {
            size_t m = 0;
            while (envp[k][m] == e[m] && e[m] != '=') m++;
            if (envp[k][m] == e[m]) break;
        }
        if (k == n) n++;                       /* new name: MAX_ENV bounds how many can be added */
        envp[k] = e;
    }
    envp[n] = NULL;
}

/* Closes every descriptor from `first` on (in the child before execve): nothing agentd holds may reach a command, whatever
 * flags it was opened with. */
static void close_from(int first) {
    if (SYS3(SYS_CLOSE_RANGE, first, ~0u, 0) == 0) return;
    unsigned long l[2] = { 1024, 1024 };
    if (SYS2(SYS_GETRLIMIT, RLIMIT_NOFILE, l) < 0 || l[0] > 65536) l[0] = 65536;
    for (unsigned long fd = (unsigned long)first; fd < l[0]; fd++) SYS1(SYS_CLOSE, fd);
}

static void set_limit(int res, unsigned long v, unsigned long hard) {
    unsigned long l[2] = { v, hard };
    SYS2(SYS_SETRLIMIT, res, l);
}

static long count_processes(void) {
    static char dents[1024];
    long fd = SYS2(SYS_OPEN, "/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC), n = 0;
    if (fd < 0) return 0;
    for (long got; (got = SYS3(SYS_GETDENTS64, fd, dents, sizeof dents)) > 0; )
        for (long off = 0; off < got; ) {
            struct dirent64 *d = (struct dirent64 *)(dents + off);
            off += d->d_reclen;
            n += d->d_name[0] >= '0' && d->d_name[0] <= '9';
        }
    SYS1(SYS_CLOSE, fd);
    return n;
}

/*
 * Forks the command with stdout and stderr on out_fd and err_fd. The child is its own session
 * and process group (no controlling terminal), reads /dev/null, runs in cwd with the resource
 * limits of the request. Returns the pid or -errno.
 */
static long launch(struct job *j, const struct req *r, int out_fd, int err_fd) {
    char *envp[NDEFAULT_ENV + MAX_ENV + 1];
    unsigned long nproc_limit = 0;

    build_env(r, envp);
    if (r->cwd && r->cwd[0]) {                              /* fail here with a proper error, not in the child */
        long d = SYS2(SYS_OPEN, r->cwd, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (d < 0) return d;
        SYS1(SYS_CLOSE, d);
    }
    if (r->nproc > 0) nproc_limit = (unsigned long)(count_processes() + r->nproc);
    j->limited = r->mem_mb > 0 || r->cpu_s > 0 || r->nproc > 0;

    long pid = SYS1(SYS_FORK, 0);
    if (pid != 0) return pid;

    char *argv[] = { "sh", "-c", (char *)r->cmd, NULL };
    SYS1(SYS_SETSID, 0);
    long nul = SYS2(SYS_OPEN, "/dev/null", O_RDONLY);
    if (nul >= 0) { SYS2(SYS_DUP2, nul, 0); if (nul > 2) SYS1(SYS_CLOSE, nul); }
    SYS2(SYS_DUP2, out_fd, 1);
    SYS2(SYS_DUP2, err_fd, 2);
    close_from(3);                                          /* the command gets 0-2 and nothing of agentd's */
    if (r->mem_mb > 0 && r->mem_mb < 4096) set_limit(RLIMIT_AS, (unsigned long)r->mem_mb << 20, (unsigned long)r->mem_mb << 20);
    if (r->cpu_s > 0) set_limit(RLIMIT_CPU, (unsigned long)r->cpu_s, (unsigned long)r->cpu_s + 2);
    if (nproc_limit) set_limit(RLIMIT_NPROC, nproc_limit, nproc_limit);
    if (r->cwd && r->cwd[0] && SYS1(SYS_CHDIR, r->cwd) < 0) SYS1(SYS_EXIT, 126);
    SYS3(SYS_EXECVE, "/bin/sh", argv, envp);
    SYS1(SYS_EXIT, 127);
    return 0;
}

static void job_describe(struct job *j, const struct req *r) {
    size_t n = 0;
    const char *c = r->cmd;
    while (c[n] && n < sizeof j->cmd - 1) { j->cmd[n] = c[n]; n++; }
    j->cmd[n] = 0;
    n = 0;
    c = r->cwd && r->cwd[0] ? r->cwd : "/";
    while (c[n] && n < sizeof j->cwd - 1) { j->cwd[n] = c[n]; n++; }
    j->cwd[n] = 0;
}

static long clamp(long v, long dflt, long lo, long hi) {
    return v < 0 ? dflt : v < lo ? lo : v > hi ? hi : v;
}

static void op_exec(const struct req *r) {
    if (!r->cmd) return bad(r, "missing cmd");
    if (running_execs() >= MAX_EXEC) return fail(r, "EAGAIN", "too many commands running", -11);
    struct job *j = job_alloc();
    if (!j) return fail(r, "EAGAIN", "job table is full", -11);
    if (audit_on) { struct sha c; mzero(&c, sizeof c); sha_update(&c, r->cmd, slen(r->cmd)); sha_hex(&c, j->cmd_sha); }

    u32 H = (u32)clamp(r->head, HEAD_DEFAULT, 0, KEEP_MAX);
    u32 T = (u32)clamp(r->tail, TAIL_DEFAULT, 0, KEEP_MAX);
    if (H + T > KEEP_MAX) T = KEEP_MAX - H;
    j->buf_size = 2 * (size_t)(H + T) + 16;
    j->buf = xalloc(j->buf_size);
    if (!j->buf) return fail(r, "ENOMEM", "no memory for output buffers", -12);

    int po[2], pe[2];
    long rc = SYS2(SYS_PIPE2, po, O_CLOEXEC);
    if (rc >= 0) {
        rc = SYS2(SYS_PIPE2, pe, O_CLOEXEC);
        if (rc < 0) { SYS1(SYS_CLOSE, po[0]); SYS1(SYS_CLOSE, po[1]); }
    }
    if (rc < 0) { xfree(j->buf, j->buf_size); return fail(r, "EMFILE", "pipe failed", rc); }

    j->exec = 1;
    j->id = next_job_id++;
    j->exec_n = next_exec_n++;
    j->spill_max = (u32)clamp(r->spill_max, SPILL_DEFAULT, 0, SPILL_LIMIT);
    job_describe(j, r);
    long pid = launch(j, r, po[1], pe[1]);
    SYS1(SYS_CLOSE, po[1]); SYS1(SYS_CLOSE, pe[1]);
    if (pid < 0) {
        SYS1(SYS_CLOSE, po[0]); SYS1(SYS_CLOSE, pe[0]);
        xfree(j->buf, j->buf_size);
        mzero(j, sizeof *j);
        return fail(r, "EAGAIN", "cannot start the command", pid);
    }
    j->pid = pid;
    j->start_ms = now_ms();
    j->deadline_ms = j->start_ms + clamp(r->timeout_ms, EXEC_TIMEOUT_MS, 1, MAX_TIMEOUT_MS);
    mcopy(j->req_id, r->id, sizeof j->req_id);
    j->reqnum = r->idnum;
    char *mem = j->buf;
    for (int i = 0; i < 2; i++) {
        struct stream *s = &j->s[i];
        s->fd = i ? pe[0] : po[0];
        s->spill = -1;
        s->H = H; s->T = T;
        s->head = mem; mem += H;
        s->tail = mem; mem += T;
    }
    j->state = J_RUN;
}

static void make_job_paths(struct job *j) {
    make_spill_path(j->paths[0], sizeof j->paths[0], "j", j->id, ".stdout");
    make_spill_path(j->paths[1], sizeof j->paths[1], "j", j->id, ".stderr");
}

static void op_spawn(const struct req *r) {
    if (!r->cmd) return bad(r, "missing cmd");
    struct job *j = job_alloc();
    if (!j) return fail(r, "EAGAIN", "job table is full", -11);
    j->id = next_job_id++;
    make_job_paths(j);
    long fo = SYS3(SYS_OPEN, j->paths[0], O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    long fe = fo < 0 ? fo : SYS3(SYS_OPEN, j->paths[1], O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fe < 0) {
        if (fo >= 0) SYS1(SYS_CLOSE, fo);
        mzero(j, sizeof *j);
        return fail(r, "EIO", "cannot create the job's output files", fe);
    }
    job_describe(j, r);
    long pid = launch(j, r, (int)fo, (int)fe);
    SYS1(SYS_CLOSE, fo); SYS1(SYS_CLOSE, fe);
    if (pid < 0) {
        SYS1(SYS_UNLINK, j->paths[0]); SYS1(SYS_UNLINK, j->paths[1]);
        mzero(j, sizeof *j);
        return fail(r, "EAGAIN", "cannot start the command", pid);
    }
    j->pid = pid;
    j->start_ms = now_ms();
    j->deadline_ms = r->timeout_ms > 0 ? j->start_ms + clamp(r->timeout_ms, 0, 1, MAX_TIMEOUT_MS * 24L) : 0;
    j->state = J_RUN;
    ok_begin(r);
    put_kv_num("job_id", j->id); put_kv_num("pid", pid);
    puts_(",\"stdout_path\":\""); put_jstr(j->paths[0], slen(j->paths[0]));
    puts_("\",\"stderr_path\":\""); put_jstr(j->paths[1], slen(j->paths[1])); puts_("\"}");
    send_out();
}

/* --- Job state ------------------------------------------------------------------ */

static const char *const hit_names[] = { "cpu", "nproc", "as" };    /* order of RL_* in the kernel */
#define NHITS 3

static void kill_job(struct job *j, int sig, int reason) {
    if (!j->kill_reason) j->kill_reason = reason;
    SYS2(SYS_KILL, -j->pid, sig);               /* the whole group; the leader may not have created it yet */
    SYS2(SYS_KILL, j->pid, sig);
}

static int term_signal(const struct job *j) { return j->status & 0x7f; }

static int exit_code(const struct job *j) {
    return term_signal(j) ? 128 + term_signal(j) : (j->status >> 8) & 0xff;
}

static const char *killed_by(const struct job *j) {
    if (j->kill_reason == KILL_TIMEOUT) return "timeout";
    if (j->kill_reason == KILL_CANCEL) return "cancel";
    if (j->kill_reason == KILL_SIGNAL) return "signal";
    if ((j->hits & 1) && (term_signal(j) == SIGXCPU || term_signal(j) == SIGKILL)) return "rlimit_cpu";
    return NULL;
}

static void put_hits(const struct job *j) {
    puts_(",\"rlimit_hits\":[");
    for (int i = 0, first = 1; i < NHITS; i++)
        if (j->hits & (1u << i)) {
            if (!first) put(',');
            first = 0;
            put('"'); puts_(hit_names[i]); put('"');
        }
    put(']');
}

/* Fields shared by exec responses, job.poll and job.wait. */
static void put_job_state(const struct job *j) {
    long end = j->state == J_RUN ? now_ms() : j->end_ms;
    const char *kb = j->state == J_RUN ? NULL : killed_by(j);
    put_kv_num("job_id", j->id); put_kv_num("pid", j->pid);
    puts_(",\"state\":\""); puts_(j->state == J_RUN ? "running" : "exited"); put('"');
    if (j->state == J_DONE) { put_kv_num("exit_code", exit_code(j)); put_kv_num("signal", term_signal(j)); }
    put_kv_num("duration_ms", end - j->start_ms);
    put_kv_bool("timed_out", j->kill_reason == KILL_TIMEOUT);
    puts_(",\"killed_by\":"); if (kb) { put('"'); puts_(kb); put('"'); } else puts_("null");
    put_kv_str("cwd", j->cwd, slen(j->cwd));
    put_hits(j);
}

static void emit_hit_events(const struct job *j) {
    for (int i = 0; i < NHITS; i++)
        if (j->hits & (1u << i)) {
            event_begin("rlimit");
            put_kv_num("job_id", j->id); put_kv_str("resource", hit_names[i], slen(hit_names[i]));
            put('}');
            send_out();
        }
}

/* --- Waiters (job.wait) -------------------------------------------------------- */

struct waiter { int used; char id[24]; long job_id, deadline_ms; };
static struct waiter waiters[MAX_JOBS];

static void reply_job_state(const char *id, const struct job *j) {
    struct req r = { .id = "" };
    mcopy(r.id, id, slen(id) + 1);
    ok_begin(&r); put_job_state(j); put('}');
    send_out();
}

static void wake_waiters(const struct job *j, long now) {
    for (int i = 0; i < MAX_JOBS; i++) {
        struct waiter *w = &waiters[i];
        if (!w->used || w->job_id != j->id) continue;
        if (j->state != J_DONE && now < w->deadline_ms) continue;
        w->used = 0;
        reply_job_state(w->id, j);
    }
}

/* --- Finishing -------------------------------------------------------------------- */

static void drain_pipes(struct job *j) {
    static char chunk[4096];
    for (int round = 0; round < 64; round++) {
        struct pollfd fds[2] = { { j->s[0].fd, POLLIN, 0 }, { j->s[1].fd, POLLIN, 0 } };
        int any = 0;
        if (SYS3(SYS_POLL, fds, 2, 0) <= 0) break;
        for (int i = 0; i < 2; i++) {
            if (j->s[i].fd < 0 || !fds[i].revents) continue;
            long n = SYS3(SYS_READ, j->s[i].fd, chunk, sizeof chunk);
            if (n > 0) { stream_add(j, &j->s[i], chunk, (u32)n); any = 1; }
            else { SYS1(SYS_CLOSE, j->s[i].fd); j->s[i].fd = -1; }
        }
        if (!any) break;
    }
}

static void finish_exec(struct job *j) {
    struct req r;
    mzero(&r, sizeof r);
    mcopy(r.id, j->req_id, sizeof r.id);
    drain_pipes(j);
    for (int i = 0; i < 2; i++) {
        if (j->s[i].fd >= 0) SYS1(SYS_CLOSE, j->s[i].fd);
        if (j->s[i].spill >= 0) SYS1(SYS_CLOSE, j->s[i].spill);
    }
    emit_hit_events(j);
    if (audit_on) {
        char x[256] = " out=", num[24], hx[65];
        fmt_u64(num, j->s[0].total); cat(x, sizeof x, num);
        cat(x, sizeof x, " err="); fmt_u64(num, j->s[1].total); cat(x, sizeof x, num);
        cat(x, sizeof x, " cmd="); cat(x, sizeof x, j->cmd_sha);
        sha_hex(&j->s[0].sha, hx); cat(x, sizeof x, " osha="); cat(x, sizeof x, hx);
        sha_hex(&j->s[1].sha, hx); cat(x, sizeof x, " esha="); cat(x, sizeof x, hx);
        audit_x("exec.done", r.id, "exit", (unsigned long long)exit_code(j), NULL, 0, x);
    }
    ok_begin(&r);
    put_job_state(j);
    put_stream("stdout", &j->s[0]);
    put_stream("stderr", &j->s[1]);
    if (!j->s[0].total && !j->s[1].total) puts_(",\"placeholder\":\"(no output)\"");
    put('}');
    send_out();
    xfree(j->buf, j->buf_size);
    mzero(j, sizeof *j);                       /* an exec call leaves nothing behind */
}

static char dent_buf[4096];
static long slurp(const char *path, char *buf, size_t cap);

/* True while a process of group `pgid` is running. A zombie nobody has reaped yet (a member whose parent died: the host's init
 * may not reap at all) is dead and does not count. Reads /proc/<pid>/stat: "pid (comm) S ppid pgrp ..." */
static int group_running(long pgid) {
    long fd = SYS2(SYS_OPEN, "/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return SYS2(SYS_KILL, -pgid, 0) != -3;           /* no procfs: the group exists as long as kill finds it */
    int alive = 0;
    for (;;) {
        long n = SYS3(SYS_GETDENTS64, fd, dent_buf, sizeof dent_buf);
        if (n <= 0) break;
        for (long off = 0; off < n && !alive;) {
            struct dirent64 *d = (struct dirent64 *)(dent_buf + off);
            off += d->d_reclen;
            const char *name = d->d_name;
            size_t nl = slen(name), k = 0;
            if (!nl || nl > 10) continue;
            while (k < nl && name[k] >= '0' && name[k] <= '9') k++;
            if (k != nl) continue;
            char path[32] = "/proc/", buf[200];
            mcopy(path + 6, name, nl);
            mcopy(path + 6 + nl, "/stat", 6);
            long len = slurp(path, buf, sizeof buf - 1);
            if (len <= 0) continue;                               /* gone */
            buf[len] = 0;
            char *p = buf + len;
            while (p > buf && *p != ')') p--;                    /* the command name may contain ')' */
            if (*p != ')' || p[1] != ' ') continue;
            char state = p[2];
            char *q = p + 4;
            long ppid = 0, pg = 0;
            if (parse_int(&q, &ppid) < 0) continue;
            while (*q == ' ') q++;
            if (parse_int(&q, &pg) < 0) continue;
            if (pg == pgid && state != 'Z' && state != 'X') alive = 1;
        }
        if (alive) break;
    }
    SYS1(SYS_CLOSE, fd);
    return alive;
}

/* A job killed for a timeout or a cancel is reported only when its whole process group has stopped running: SIGKILL to a group
 * is delivered one process at a time, so the leader can be reaped while members still run. Bounded (2 s): a member stuck in
 * the kernel must not hold the reply for long. */
static void wait_group_gone(struct job *j) {
    if (j->kill_reason != KILL_TIMEOUT && j->kill_reason != KILL_CANCEL) return;
    for (int i = 0; i < 1000; i++) {
        if (!group_running(j->pid)) return;
        if (i % 50 == 49) SYS2(SYS_KILL, -j->pid, SIGKILL);       /* a member forked after the first signal */
        msleep(2);
    }
}

static void job_exited(struct job *j, int status) {
    wait_group_gone(j);
    j->status = status;
    j->end_ms = now_ms();
    j->state = J_DONE;
    if (j->exec) {
        wake_waiters(j, j->end_ms);           /* job.wait on an exec call gets the state before the result */
        finish_exec(j);
        return;
    }
    emit_hit_events(j);
    if (audit_on) {
        char idb[24], x[1] = "";
        fmt_u64(idb, (unsigned long long)j->id);
        audit_x("job.exit", idb, "exit", (unsigned long long)exit_code(j), NULL, 0, x);
    }
    event_begin("job.exit");
    put_job_state(j); put('}');
    send_out();
    wake_waiters(j, j->end_ms);
}

/* Reads the RlimitHits line of /proc/<pid>/status; returns false while the process is not a zombie yet. */
static int zombie_hits(struct job *j) {
    char path[32] = "/proc/", num[12], buf[320];
    fmt_u(num, (unsigned long)j->pid);
    cat(path, sizeof path, num); cat(path, sizeof path, "/status");
    long fd = SYS2(SYS_OPEN, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 1;                        /* no procfs (host test): reap and report no hits */
    long n = SYS3(SYS_READ, fd, buf, sizeof buf - 1);
    SYS1(SYS_CLOSE, fd);
    if (n <= 0) return 1;
    buf[n] = 0;
    int zombie = 0;
    for (long i = 0; i + 8 < n; i++) {
        if (buf[i] == 'S' && buf[i + 1] == 't' && buf[i + 2] == 'a' && buf[i + 3] == 't' &&
            buf[i + 4] == 'e' && buf[i + 5] == ':') {
            long k = i + 6;
            while (buf[k] == ' ' || buf[k] == '\t') k++;
            zombie = buf[k] == 'Z';
        }
        if (buf[i] == 'R' && buf[i + 1] == 'l' && buf[i + 2] == 'i' && buf[i + 3] == 'm' && buf[i + 4] == 'i' &&
            buf[i + 5] == 't' && buf[i + 6] == 'H') {
            long k = i;
            while (k < n && buf[k] != '\t' && buf[k] != '\n') k++;
            j->hits = 0;
            for (k++; k < n && buf[k] != '\n'; ) {
                for (int h = 0; h < NHITS; h++) {
                    size_t l = slen(hit_names[h]);
                    size_t m = 0;
                    while (m < l && buf[k + (long)m] == hit_names[h][m]) m++;
                    if (m == l && (buf[k + (long)l] == ',' || buf[k + (long)l] == '\n')) j->hits |= 1u << h;
                }
                while (k < n && buf[k] != ',' && buf[k] != '\n') k++;
                if (buf[k] == ',') k++;
            }
        }
    }
    return zombie;
}

static void reap_children(void) {
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &jobs[i];
        int status = 0;
        if (j->state != J_RUN) continue;
        if (j->limited && !zombie_hits(j)) continue;
        if (SYS4(SYS_WAIT4, j->pid, &status, WNOHANG, 0) == j->pid) job_exited(j, status);
    }
}

static void check_deadlines(long now) {
    for (int i = 0; i < MAX_JOBS; i++) {
        struct job *j = &jobs[i];
        if (j->state == J_RUN && j->deadline_ms && now >= j->deadline_ms && !j->kill_reason)
            kill_job(j, SIGKILL, KILL_TIMEOUT);
        if (waiters[i].used) {
            struct job *w = job_find(waiters[i].job_id);
            if (!w) waiters[i].used = 0;
            else wake_waiters(w, now);
        }
    }
}

static long next_deadline(void) {
    long d = 0;
    for (int i = 0; i < MAX_JOBS; i++) {
        if (jobs[i].state == J_RUN && jobs[i].deadline_ms && !jobs[i].kill_reason &&
            (!d || jobs[i].deadline_ms < d)) d = jobs[i].deadline_ms;
        if (waiters[i].used && (!d || waiters[i].deadline_ms < d)) d = waiters[i].deadline_ms;
    }
    return d;
}

/* --- Job operations ------------------------------------------------------------- */

static struct job *need_job(const struct req *r) {
    if (r->job_id < 0) { bad(r, "missing job_id"); return NULL; }
    struct job *j = job_find(r->job_id);
    if (!j) fail(r, "ESRCH", "no such job", -3);
    return j;
}

static void op_job_poll(const struct req *r) {
    struct job *j = need_job(r);
    if (!j) return;
    ok_begin(r); put_job_state(j);
    if (!j->exec) {
        put_kv_str("stdout_path", j->paths[0], slen(j->paths[0]));
        put_kv_str("stderr_path", j->paths[1], slen(j->paths[1]));
    }
    put_kv_str("cmd", j->cmd, slen(j->cmd));
    put('}');
    send_out();
}

static void op_job_wait(const struct req *r) {
    struct job *j = need_job(r);
    if (!j) return;
    long t = clamp(r->timeout_ms, 30000, 0, MAX_TIMEOUT_MS);
    if (j->state == J_DONE || !t) return op_job_poll(r);
    for (int i = 0; i < MAX_JOBS; i++)
        if (!waiters[i].used) {
            waiters[i].used = 1; waiters[i].job_id = j->id;
            waiters[i].deadline_ms = now_ms() + t;
            mcopy(waiters[i].id, r->id, sizeof waiters[i].id);
            return;
        }
    fail(r, "EAGAIN", "too many waiters", -11);
}

static void op_job_signal(const struct req *r) {
    struct job *j = need_job(r);
    if (!j) return;
    long sig = r->sig < 0 ? SIGTERM : r->sig;
    if (sig < 1 || sig > 31) return bad(r, "sig must be 1..31");
    if (j->state != J_RUN) return fail(r, "ESRCH", "job has exited", -3);
    kill_job(j, (int)sig, KILL_SIGNAL);
    ok_begin(r); put('}');
    send_out();
}

static void op_job_list(const struct req *r) {
    long now = now_ms();
    ok_begin(r);
    puts_(",\"jobs\":[");
    for (int i = 0, first = 1; i < MAX_JOBS; i++) {
        struct job *j = &jobs[i];
        if (j->state == J_FREE || olen + 400 + OUT_RESERVE > OUT_CAP) continue;
        if (!first) put(',');
        first = 0;
        puts_("{\"job_id\":"); put_num(j->id);
        put_kv_num("pid", j->pid);
        puts_(",\"state\":\""); puts_(j->state == J_RUN ? "running" : "exited"); put('"');
        put_kv_bool("exec", j->exec);
        put_kv_num("age_ms", now - j->start_ms);
        put_kv_str("cmd", j->cmd, slen(j->cmd));
        put('}');
    }
    puts_("]}");
    send_out();
}

static void op_job_release(const struct req *r) {
    struct job *j = need_job(r);
    if (!j) return;
    if (j->state == J_RUN) return fail(r, "EBUSY", "job is still running", -16);
    job_files_remove(j);
    mzero(j, sizeof *j);
    ok_begin(r); put('}');
    send_out();
}

/* Reads up to limit bytes of path at offset into buf; returns the count, or -errno. size gets the file size. */
#define FILE_CAP FS_CHUNK
static u8 file_buf[FILE_CAP];

static long read_at(const char *path, long offset, long limit, long *size, u8 *buf) {
    struct kstat st;
    long fd = open_regular(path, 0, &st);
    if (fd < 0) return fd;
    *size = (long)st.st_size;
    if (offset > 0) {
        long rc = SYS3(SYS_LSEEK, fd, offset, 0);
        if (rc < 0) { SYS1(SYS_CLOSE, fd); return rc; }
    }
    long got = 0;
    while (got < limit) {
        long n = SYS3(SYS_READ, fd, buf + got, limit - got);
        if (n < 0 && got == 0) { SYS1(SYS_CLOSE, fd); return n; }
        if (n <= 0) break;
        got += n;
        if (*size > 0 && offset + got >= *size) break;     /* all of it; a file in /proc says 0 and is read to its end */
    }
    SYS1(SYS_CLOSE, fd);
    return got;
}

static void op_job_tail(const struct req *r) {
    struct job *j = need_job(r);
    if (!j) return;
    if (j->exec) return bad(r, "exec output comes with the result");
    int err = r->stream && seq(r->stream, "stderr");
    if (r->stream && !err && !seq(r->stream, "stdout")) return bad(r, "stream must be stdout or stderr");
    long offset = r->offset < 0 ? 0 : r->offset, size = -1;
    long want = clamp(r->limit, 8000, 0, 32 * 1024);   /* escaping can grow text sixfold: stay inside one frame */
    long got = read_at(j->paths[err], offset, want, &size, file_buf);
    if (got < 0) return fail(r, NULL, "read failed", got);
    ok_begin(r);
    put_kv_num("offset", offset); put_kv_num("len", got); put_kv_num("next_offset", offset + got);
    put_kv_num("size", size);
    put_kv_bool("eof", j->state == J_DONE && offset + got >= size);
    puts_(",\"text\":\""); put_jstr((char *)file_buf, (size_t)got);
    puts_("\"}");
    send_out();
}

static void op_cancel(const struct req *r) {
    for (int i = 0; i < MAX_JOBS; i++)
        if (jobs[i].state == J_RUN && jobs[i].exec && r->target >= 0 && jobs[i].reqnum == r->target) {
            kill_job(&jobs[i], SIGKILL, KILL_CANCEL);
            ok_begin(r); put_kv_bool("cancelled", 1); put('}');
            return send_out();
        }
    ok_begin(r); put_kv_bool("cancelled", 0); put('}');      /* already finished: not an error */
    send_out();
}

/* --- File system operations ---------------------------------------------------------- */

static const char *type_name(u32 mode) {
    switch (mode & S_IFMT) {
    case 0040000: return "dir";
    case 0100000: return "file";
    case 0120000: return "symlink";
    case 0020000: return "chr";
    case 0060000: return "blk";
    case 0010000: return "fifo";
    case 0140000: return "sock";
    default: return "other";
    }
}

static void put_stat(const struct kstat *st) {
    puts_(",\"type\":\""); puts_(type_name(st->st_mode));
    puts_("\",\"size\":"); put_num((long)st->st_size);
    puts_(",\"mode\":"); put_num(st->st_mode & 07777);
    puts_(",\"uid\":"); put_num(st->st_uid);
    puts_(",\"gid\":"); put_num(st->st_gid);
    puts_(",\"mtime\":"); put_num(st->st_mtime);
    puts_(",\"blocks\":"); put_num((long)st->st_blocks);        /* a lazy context stub has none until it holds data */
}

static void op_fs_stat(const struct req *r) {
    struct kstat st;
    if (!r->path) return bad(r, "missing path");
    long rc = SYS2(SYS_LSTAT, r->path, &st);
    if (rc < 0) return fail(r, NULL, "stat failed", rc);
    ok_begin(r); put_stat(&st); put('}');
    send_out();
}

/* Where a raw reply has its data in out[]. The object in front of it is made at the start of out[] once the length is known:
 * an id of at most 23 bytes and seven short fields, less than half of this. */
#define RAW_AT 512

static void op_fs_read(const struct req *r) {
    long size = -1;
    if (!r->path) return bad(r, "missing path");
    long want = clamp(r->limit, 64 * 1024, 0, FILE_CAP);
    long offset = r->offset < 0 ? 0 : r->offset;
    int raw = r->raw_reply && !rx_credit;
    long got = read_at(r->path, offset, want, &size, raw ? (u8 *)out + RAW_AT : file_buf);
    if (got < 0) return fail(r, NULL, "read failed", got);
    ok_begin(r);
    put_kv_num("size", size); put_kv_num("offset", offset); put_kv_num("len", got);
    put_kv_bool("eof", size >= 0 && offset + got >= size);
    if (raw) {
        /* the bytes as they are behind the object and a NUL, as in a raw fs.write; the object is moved up to them */
        put_kv_num("raw", got); put('}'); put(0);
        char *f = out + RAW_AT - olen;
        mcopy(f, out, olen);
        return send_frame(f, olen + (size_t)got);
    }
    puts_(",\"data\":\""); put_b64(file_buf, (size_t)got); puts_("\"}");
    send_out();
}

/*
 * fs.hash: the sha256 of every 64 KiB chunk of a regular file (the chunking of the context manifests), starting at chunk `offset`,
 * at most HASH_PER_REPLY per reply (more:true: ask again with a later offset). Lets the host decide by content whether a file
 * differs from its manifest without reading it over the link. Results for files of up to HASH_CACHE_CHUNKS chunks are kept,
 * keyed by (dev, ino, size, mtime, ctime) with nanoseconds, so a second diff of untouched files hashes nothing.
 */
#define HASH_CHUNK 65536
#define HASH_PER_REPLY 512
#define HASH_CACHE_CHUNKS 16
#define HASH_CACHE_ENTRIES 64
static struct hcache {
    int used, n;
    unsigned long long dev, ino;
    long long size, mt, mtn, ct, ctn;
    char hx[HASH_CACHE_CHUNKS][65];
} hcache[HASH_CACHE_ENTRIES];
static int hcache_next;

static int hkey_eq(const struct hcache *h, const struct kstat *st) {
    return h->used && h->dev == st->st_dev && h->ino == st->st_ino && h->size == st->st_size && h->mt == st->st_mtime &&
           h->mtn == st->st_mtime_nsec && h->ct == st->st_ctime && h->ctn == st->st_ctime_nsec;
}

static void op_fs_hash(const struct req *r) {
    if (!r->path) return bad(r, "missing path");
    struct kstat st, st2;
    long fd = open_regular(r->path, O_NOFOLLOW, &st);
    if (fd == -22) return fail(r, "EINVAL", "not a regular file", -22);
    if (fd < 0) return fail(r, NULL, "open failed", fd);
    long total = (long)((st.st_size + HASH_CHUNK - 1) / HASH_CHUNK);
    long first = r->offset < 0 ? 0 : r->offset;
    long last = first + HASH_PER_REPLY < total ? first + HASH_PER_REPLY : total;
    struct hcache *hc = NULL;
    if (total <= HASH_CACHE_CHUNKS) {
        for (int i = 0; i < HASH_CACHE_ENTRIES; i++) if (hkey_eq(&hcache[i], &st)) { hc = &hcache[i]; break; }
    }
    char hx[65];
    int fill = 0;
    if (!hc) {
        if (total <= HASH_CACHE_CHUNKS) { hc = &hcache[hcache_next++ % HASH_CACHE_ENTRIES]; fill = 1; }
    }
    ok_begin(r);
    put_kv_num("size", (long)st.st_size); put_kv_num("chunks_total", total);
    put_kv_num("mtime", (long)st.st_mtime); put_kv_num("mtime_nsec", (long)st.st_mtime_nsec);
    put_kv_num("ctime", (long)st.st_ctime); put_kv_num("ctime_nsec", (long)st.st_ctime_nsec);
    put_kv_num("ino", (long)st.st_ino); put_kv_num("blocks", (long)st.st_blocks);
    puts_(",\"chunks\":[");
    if (fill) { mzero(hc, sizeof *hc); hc->used = 0; }
    for (long c = first; c < last; c++) {
        const char *src;
        if (hc && !fill && hc->used) {
            src = hc->hx[c];
        } else {
            struct sha shc;
            mzero(&shc, sizeof shc);
            long got = 0;
            SYS3(SYS_LSEEK, fd, c * (long)HASH_CHUNK, 0);
            while (got < HASH_CHUNK) {
                long n = SYS3(SYS_READ, fd, file_buf, HASH_CHUNK - got);
                if (n == -EINTR_) continue;
                if (n <= 0) break;
                sha_update(&shc, file_buf, (size_t)n);
                got += n;
            }
            sha_hex(&shc, hx);
            src = hx;
            if (fill) { mcopy(hc->hx[c], hx, 65); }
        }
        if (c > first) put(',');
        put('"'); puts_(src); put('"');
    }
    puts_("],\"more\":"); put_bool(last < total);
    if (fill) {
        long ok = SYS2(SYS_FSTAT, fd, &st2) == 0 && st2.st_size == st.st_size && st2.st_mtime == st.st_mtime && st2.st_mtime_nsec == st.st_mtime_nsec;
        if (ok && first == 0 && last == total) {
            hc->used = 1; hc->n = (int)total; hc->dev = st.st_dev; hc->ino = st.st_ino; hc->size = st.st_size;
            hc->mt = st.st_mtime; hc->mtn = st.st_mtime_nsec; hc->ct = st.st_ctime; hc->ctn = st.st_ctime_nsec;
        }
    }
    put('}');
    SYS1(SYS_CLOSE, fd);
    send_out();
}

/*
 * Replaces a file atomically: the data goes to a temporary file in the same directory, which is
 * renamed over the target when the last chunk (more:false) has arrived. One chunked upload can be
 * open at a time; a write to another path abandons it. append:true appends in place instead.
 *
 * "offset" is the number of bytes of this upload that the host sent before this chunk. Offset 0 starts the upload
 * afresh, so the retry of an upload that was abandoned half way does not continue the abandoned temporary file; a later
 * offset must be exactly where the open upload of that path stands, or the chunk is refused and the upload dropped:
 * after one failed chunk every chunk that follows it fails too, and nothing is renamed into place. A host that sends
 * no offset gets the behaviour from before the field existed (chunks of one path are appended as they come).
 */
static struct { long fd; long size; char path[256], tmp[288]; } upload = { -1, 0, "", "" };

/* "<path>.agentd-<16 hex digits>", created with O_EXCL|O_NOFOLLOW: nobody can have put a file or a link there first. */
static long upload_open(const char *path, size_t plen, long mode) {
    static const char hex[] = "0123456789abcdef";
    long fd = -17;
    for (int tries = 0; tries < 8 && fd == -17; tries++) {
        unsigned char r[8];
        if (SYS3(SYS_GETRANDOM, r, sizeof r, 0) != (long)sizeof r) return -5;
        mcopy(upload.tmp, path, plen);
        mcopy(upload.tmp + plen, ".agentd-", 8);
        for (int i = 0; i < 8; i++) { upload.tmp[plen + 8 + 2 * i] = hex[r[i] >> 4]; upload.tmp[plen + 9 + 2 * i] = hex[r[i] & 15]; }
        upload.tmp[plen + 24] = 0;
        fd = SYS3(SYS_OPEN, upload.tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    }
    return fd;
}

static void upload_abort(void) {
    if (upload.fd < 0) return;
    SYS1(SYS_CLOSE, upload.fd);
    SYS1(SYS_UNLINK, upload.tmp);
    upload.fd = -1;
}

/* Whether a rename over a file needs the new file synced first to be all or nothing after a power cut. ext2 writes the data
 * of every file before any name, and keeps the old file until the new name is out (tested: tools/ext2crash/replace.py), and
 * tmpfs has nothing to lose. A sync here never made the answer durable: the rename that follows it is not synced. It cost
 * an upload of 1 KiB three flushes of the disk and more waits than everything else together. */
static int rename_needs_sync(int fd) {
    long st[16] = { 0 };                        /* struct statfs: f_type comes first */
    return SYS2(SYS_FSTATFS, fd, st) < 0 || (st[0] != 0xEF53 && st[0] != 0x01021994);
}

static void op_fs_write(const struct req *r) {
    if (!r->path || !r->data) return bad(r, "missing path or data");
    long n = r->raw >= 0 ? r->raw : b64_decode((char *)r->data, r->data_len);
    if (n < 0) return bad(r, "data is not base64");
    long mode = r->mode < 0 ? 0644 : r->mode;
    size_t plen = slen(r->path);
    if (plen == 0 || plen >= sizeof upload.path) return fail(r, "ENAMETOOLONG", "path too long", -36);

    if (r->append) {
        long fd = SYS3(SYS_OPEN, r->path, O_WRONLY | O_CREAT | O_APPEND | O_NOFOLLOW | O_CLOEXEC, mode);   /* never through a planted link */
        if (fd < 0) return fail(r, NULL, "open failed", fd);
        long rc = write_all((int)fd, r->data, (size_t)n);
        long crc = SYS1(SYS_CLOSE, fd);
        if (rc < 0 || crc < 0) return fail(r, NULL, "write failed", rc < 0 ? rc : crc);
        ok_begin(r); put_kv_num("written", n); put_kv_bool("committed", 1); put('}');
        return send_out();
    }
    if (upload.fd >= 0 && (!seq(upload.path, r->path) || r->offset == 0)) upload_abort();
    if (r->offset > 0 && (upload.fd < 0 || upload.size != r->offset)) {
        upload_abort();
        return fail(r, "out_of_sequence", "chunk does not continue the upload (an earlier chunk failed or was lost)", 0);
    }
    if (upload.fd < 0) {
        mcopy(upload.path, r->path, plen + 1);
        upload.fd = upload_open(r->path, plen, mode);
        if (upload.fd < 0) { long e = upload.fd; upload.fd = -1; return fail(r, NULL, "open failed", e); }
        upload.size = 0;
    }
    long rc = write_all((int)upload.fd, r->data, (size_t)n);
    if (rc < 0) { upload_abort(); return fail(r, NULL, "write failed", rc); }
    upload.size += n;
    if (!r->more) {
        if (rename_needs_sync((int)upload.fd)) SYS1(SYS_FSYNC, upload.fd);
        long crc = SYS1(SYS_CLOSE, upload.fd);
        upload.fd = -1;
        if (crc >= 0) crc = SYS2(SYS_RENAME, upload.tmp, upload.path);
        if (crc < 0) { SYS1(SYS_UNLINK, upload.tmp); return fail(r, NULL, "commit failed", crc); }
    }
    ok_begin(r); put_kv_num("written", n); put_kv_bool("committed", !r->more); put('}');
    send_out();
}

static char dent_buf[4096];

static void op_fs_list(const struct req *r) {
    char full[512];
    if (!r->path) return bad(r, "missing path");
    size_t plen = slen(r->path);
    if (plen + 258 > sizeof full) return fail(r, "ENAMETOOLONG", "path too long", -36);
    long fd = SYS2(SYS_OPEN, r->path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return fail(r, NULL, "open failed", fd);
    mcopy(full, r->path, plen);
    if (plen && full[plen - 1] != '/') full[plen++] = '/';

    ok_begin(r);
    puts_(",\"entries\":[");
    long skip = r->offset < 0 ? 0 : r->offset, seen = 0;
    int first = 1, clipped = 0;
    for (;;) {
        long n = SYS3(SYS_GETDENTS64, fd, dent_buf, sizeof dent_buf);
        if (n <= 0) break;
        for (long off = 0; off < n && !clipped;) {
            struct dirent64 *d = (struct dirent64 *)(dent_buf + off);
            off += d->d_reclen;
            if (seq(d->d_name, ".") || seq(d->d_name, "..")) continue;
            if (seen++ < skip) continue;
            if (olen + 600 + OUT_RESERVE > OUT_CAP) { clipped = 1; break; }
            size_t nl = slen(d->d_name);
            if (nl > 255) continue;
            mcopy(full + plen, d->d_name, nl + 1);
            if (!first) put(',');
            first = 0;
            puts_("{\"name\":\""); put_jstr(d->d_name, nl); put('"');
            struct kstat st;
            if (SYS2(SYS_LSTAT, full, &st) == 0) put_stat(&st);
            put('}');
        }
        if (clipped) break;
    }
    SYS1(SYS_CLOSE, fd);
    puts_("],\"truncated\":"); put_bool(clipped); put('}');
    send_out();
}

static long mkdir_parents(char *path) {
    long rc = 0;
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        rc = SYS2(SYS_MKDIR, path, 0755);
        *p = '/';
        if (rc < 0 && rc != -17) return rc;
    }
    return 0;
}

static void op_fs_mkdir(const struct req *r) {
    char path[512];
    if (!r->path) return bad(r, "missing path");
    size_t plen = slen(r->path);
    if (!plen || plen >= sizeof path) return fail(r, "ENAMETOOLONG", "path too long", -36);
    mcopy(path, r->path, plen + 1);
    if (r->parents) {
        long rc = mkdir_parents(path);
        if (rc < 0) return fail(r, NULL, "mkdir failed", rc);
    }
    long rc = SYS2(SYS_MKDIR, path, 0755);
    if (rc < 0 && !(r->parents && rc == -17)) return fail(r, NULL, "mkdir failed", rc);
    ok_begin(r); put_kv_bool("created", rc == 0); put('}');
    send_out();
}

/* Removes `name` in the directory dirfd; directories only if recursive. The walk goes from directory descriptor to directory
 * descriptor and never follows a symbolic link: an entry swapped for a link while the walk runs is removed as a link (or
 * refused), never entered. Returns 0 or -errno. */
static long remove_at(long dirfd, const char *name, int recursive, int depth) {
    struct kstat st;
    long rc = SYS4(SYS_NEWFSTATAT, dirfd, name, &st, AT_SYMLINK_NOFOLLOW);
    if (rc < 0) return rc;
    if ((st.st_mode & S_IFMT) != S_IFDIR) return SYS3(SYS_UNLINKAT, dirfd, name, 0);
    if (!recursive) return SYS3(SYS_UNLINKAT, dirfd, name, AT_REMOVEDIR);
    if (depth > 12) return -36;
    long fd = SYS4(SYS_OPENAT, dirfd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
    if (fd < 0) return fd;
    char dents[1024], child[256];
    for (int pass = 0; pass < 100000; pass++) {          /* removing entries moves the directory, so rescan until empty */
        long removed = 0;
        SYS3(SYS_LSEEK, fd, 0, 0);
        long n = SYS3(SYS_GETDENTS64, fd, dents, sizeof dents);
        for (long off = 0; off < n; ) {
            struct dirent64 *d = (struct dirent64 *)(dents + off);
            off += d->d_reclen;
            if (seq(d->d_name, ".") || seq(d->d_name, "..")) continue;
            size_t nl = slen(d->d_name);
            if (nl > 255) continue;
            mcopy(child, d->d_name, nl + 1);
            rc = remove_at(fd, child, 1, depth + 1);
            if (rc < 0) { SYS1(SYS_CLOSE, fd); return rc; }
            removed++;
        }
        if (n < 0) { SYS1(SYS_CLOSE, fd); return n; }
        if (!removed) break;
    }
    SYS1(SYS_CLOSE, fd);
    return SYS3(SYS_UNLINKAT, dirfd, name, AT_REMOVEDIR);
}

static long remove_tree(const char *path, int recursive, int depth) { return remove_at(AT_FDCWD, path, recursive, depth); }

static void op_fs_remove(const struct req *r) {
    if (!r->path) return bad(r, "missing path");
    if (seq(r->path, "/")) return fail(r, "EPERM", "refusing to remove /", -1);
    long rc = remove_tree(r->path, r->recursive, 0);
    if (rc < 0) return fail(r, NULL, "remove failed", rc);
    ok_begin(r); put('}');
    send_out();
}

/* --- System information ------------------------------------------------------------- */

static long slurp(const char *path, char *buf, size_t cap) {
    long fd = SYS2(SYS_OPEN, path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    size_t got = 0;
    while (got + 1 < cap) {
        long n = SYS3(SYS_READ, fd, buf + got, cap - 1 - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    SYS1(SYS_CLOSE, fd);
    buf[got] = 0;
    return (long)got;
}

/* Finds "Key:" at a line start; returns the value text (leading blanks skipped). */
static const char *field(const char *text, const char *key) {
    size_t kl = slen(key);
    for (const char *p = text; *p; ) {
        size_t i = 0;
        while (i < kl && p[i] == key[i]) i++;
        if (i == kl && p[kl] == ':') {
            p += kl + 1;
            while (*p == ' ' || *p == '\t') p++;
            return p;
        }
        while (*p && *p != '\n') p++;
        if (*p) p++;
    }
    return NULL;
}

static size_t line_len(const char *s) {
    size_t n = 0;
    while (s[n] && s[n] != '\n') n++;
    return n;
}

static char proc_buf[2048];

static void op_sys_ps(const struct req *r) {
    long fd = SYS2(SYS_OPEN, "/proc", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return fail(r, NULL, "/proc is not available", fd);
    ok_begin(r);
    puts_(",\"processes\":[");
    int first = 1, clipped = 0;
    for (;;) {
        long n = SYS3(SYS_GETDENTS64, fd, dent_buf, sizeof dent_buf);
        if (n <= 0) break;
        for (long off = 0; off < n && !clipped;) {
            struct dirent64 *d = (struct dirent64 *)(dent_buf + off);
            off += d->d_reclen;
            const char *name = d->d_name;
            if (*name < '0' || *name > '9') continue;
            size_t nl = slen(name);
            if (nl > 10) continue;
            size_t k = 0;
            while (k < nl && name[k] >= '0' && name[k] <= '9') k++;
            if (k != nl) continue;
            if (olen + 400 + OUT_RESERVE > OUT_CAP) { clipped = 1; break; }
            char path[32] = "/proc/";
            mcopy(path + 6, name, nl);
            mcopy(path + 6 + nl, "/status", 8);
            if (slurp(path, proc_buf, sizeof proc_buf) < 0) continue;   /* exited */
            const char *nm = field(proc_buf, "Name"), *stt = field(proc_buf, "State");
            const char *pp = field(proc_buf, "PPid");
            if (!first) put(',');
            first = 0;
            puts_("{\"pid\":"); puts_(name);
            puts_(",\"name\":\""); if (nm) put_jstr(nm, line_len(nm)); put('"');
            puts_(",\"state\":\""); if (stt) put_jstr(stt, line_len(stt)); put('"');
            puts_(",\"ppid\":");
            long ppid = 0;
            if (pp) { char *q = (char *)pp; if (parse_int(&q, &ppid) < 0) ppid = 0; }
            put_num(ppid);
            put('}');
        }
        if (clipped) break;
    }
    SYS1(SYS_CLOSE, fd);
    puts_("],\"truncated\":"); put_bool(clipped); put('}');
    send_out();
}

static void op_sys_info(const struct req *r) {
    char un[6][65];
    static const char *const keys[] = { "sysname", "nodename", "release", "version", "machine" };
    ok_begin(r);
    if (SYS1(SYS_UNAME, un) == 0)
        for (int i = 0; i < 5; i++) put_kv_str(keys[i], un[i], slen(un[i]));
    long n = slurp("/proc/meminfo", proc_buf, sizeof proc_buf);
    if (n >= 0) put_kv_str("meminfo", proc_buf, (size_t)n);
    n = slurp("/proc/uptime", proc_buf, sizeof proc_buf);
    if (n >= 0) put_kv_str("uptime", proc_buf, (size_t)n);
    put('}');
    send_out();
}

/* --- Dispatch --------------------------------------------------------------------- */

#define PROTO_VERSION 1

static void put_hello(void) {
    puts_(",\"proto\":"); put_num(PROTO_VERSION);
    puts_(",\"agent\":\"agentd\",\"max_frame\":"); put_num(MAX_FRAME);
    put_kv_num("max_jobs", MAX_JOBS); put_kv_num("max_exec", MAX_EXEC);
    put_kv_num("fs_chunk", FS_CHUNK); put_kv_num("env_max", MAX_ENV);
    put_kv_bool("fs_write_offset", 1);                  /* fs.write checks "offset": chunks may be sent ahead of their replies */
    if (!rx_credit) put_kv_bool("fs_write_raw", 1);     /* fs.write takes its data unencoded; a recording's digests are of base64 */
    if (!rx_credit) put_kv_bool("fs_read_raw", 1);      /* and fs.read sends it so when asked with "raw_reply" */
    put_kv_str("spill_dir", spill_dir, slen(spill_dir));
    puts_(",\"rlimits\":[\"cpu_s\",\"mem_mb\",\"nproc\"]");
    put_kv_num("up_ms", now_ms());
}


/* --- Context mounts (docs/agent-vm/context.md) -----------------------------------------------------------------
 * A host directory is mounted under /ctx/<name> as a tree of lazy files: ctx.begin starts a mount, ctx.add carries the
 * manifest (lines "T<TAB>mode<TAB>size<TAB>path<TAB>target<TAB>chunk,chunk,...", T = d, f or l; text, base64 in the
 * request) and creates the tree, ctx.end compares the sha256 of everything received with the root the host claims.
 * File data is not sent: the kernel (tmpfs + /dev/ctxfs) asks for a lazy file's data when it is opened; agentd sends a
 * ctx.need event per chunk (sha256) and the host answers with ctx.data; a chunk is accepted only if its sha256 is one
 * that was asked for, then written into the file through /dev/ctxfs. Every completed file leaves a ctx.fetch audit line. */
static void sha_field(char *x, size_t cap, const char *name, const void *p, size_t n);
#define CTX_MOUNTS   4
#define CTX_ENTRIES  20000
#define CTX_POOL     (2 * 1024 * 1024)
#define CTX_CHUNKS   65536
#define CTX_PENDING  16
#define CTX_WINDOW   8
#define CTX_CHUNK    65536
#define CTX_TIMEOUT_MS 60000

struct cmount { int used, ended; char name[40], root[64]; struct sha run; unsigned long long bytes; u32 files, first, last, bad; char root_hex[65]; };
struct cent { u32 path_off, size, chunk0, nchunks; u8 mount, state; };      /* state: 0 dir/link, 1 stub, 2 filled */
struct cpend { int used, failed, err; const char *why; u32 ent, next, remaining; long deadline; u32 flight[CTX_WINDOW]; int nflight; };

static struct cmount cmounts[CTX_MOUNTS];
static struct cent *cents;
static char *cpool;
static u8 *chash;                       /* 32 bytes per chunk */
static u32 n_ents, n_pool, n_chunks;
static struct cpend cpend[CTX_PENDING];
static long ctx_fd = -1;
static u32 ctx_bad_data;
static int ctx_tmpfs;
static char ctx_wbuf[CTX_CHUNK + 160];

static int ctx_init(void) {
    if (cents) return 1;
    long a = anon_map(CTX_ENTRIES * sizeof *cents), b = anon_map(CTX_POOL), c = anon_map((size_t)CTX_CHUNKS * 32);
    if (a < 0 || b < 0 || c < 0) return 0;
    cents = (struct cent *)a; cpool = (char *)b; chash = (u8 *)c;
    return 1;
}

static const char *ctx_path(u32 e) { return cpool + cents[e].path_off; }

static int ctx_name_ok(const char *n) {
    size_t l = slen(n);
    if (!l || l >= sizeof ((struct cmount *)0)->name) return 0;
    for (size_t i = 0; i < l; i++) {
        char c = n[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) return 0;
    }
    return !(n[0] == '.');
}

static struct cmount *ctx_find(const char *name) {
    for (int i = 0; i < CTX_MOUNTS; i++) if (cmounts[i].used && seq(cmounts[i].name, name)) return &cmounts[i];
    return NULL;
}

static int hex2(const char *p) {
    int a = hexv(p[0]), b = hexv(p[1]);
    return a < 0 || b < 0 ? -1 : a * 16 + b;
}

static void ctx_hex(const u8 *h, char out[65]) {
    static const char d[] = "0123456789abcdef";
    for (int i = 0; i < 32; i++) { out[2 * i] = d[h[i] >> 4]; out[2 * i + 1] = d[h[i] & 15]; }
    out[64] = 0;
}

/* A command line for /dev/ctxfs: "verb a b c\n" + payload. */
static long ctx_cmd(const char *verb, unsigned long a, unsigned long b, unsigned long c, const void *pl, size_t n) {
    char num[24];
    size_t k = 0;
    ctx_wbuf[0] = 0;
    cat(ctx_wbuf, sizeof ctx_wbuf, verb);
    cat(ctx_wbuf, sizeof ctx_wbuf, " "); fmt_u64(num, a); cat(ctx_wbuf, sizeof ctx_wbuf, num);
    cat(ctx_wbuf, sizeof ctx_wbuf, " "); fmt_u64(num, b); cat(ctx_wbuf, sizeof ctx_wbuf, num);
    if (c != (unsigned long)-1) { cat(ctx_wbuf, sizeof ctx_wbuf, " "); fmt_u64(num, c); cat(ctx_wbuf, sizeof ctx_wbuf, num); }
    k = slen(ctx_wbuf);
    ctx_wbuf[k++] = '\n';
    if (n) mcopy(ctx_wbuf + k, pl, n);
    return SYS3(SYS_WRITE, ctx_fd, ctx_wbuf, k + n);
}

/* A descriptor of the directory that holds `rel` (a path below the mount root), walked one component at a time without
 * following a symbolic link, and the last component in *leaf (pointing into buf). Negative errno on failure. */
static long ctx_parent(const struct cmount *m, const char *rel, char *buf, size_t cap, const char **leaf) {
    size_t n = slen(rel);
    if (n + 1 > cap) return -36;
    mcopy(buf, rel, n + 1);
    long fd = SYS2(SYS_OPEN, m->root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    char *c = buf;
    for (char *p = buf; fd >= 0 && *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        long nfd = SYS4(SYS_OPENAT, fd, c, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        SYS1(SYS_CLOSE, fd);
        fd = nfd;
        c = p + 1;
    }
    *leaf = c;
    return fd;
}

/* One manifest line (NUL-terminated, tabs kept) -> an object in the tree. Returns 0 or an error text. */
static const char *ctx_line(struct cmount *m, int mi, char *line) {
    char *f[7]; int nf = 0;
    f[nf++] = line;
    for (char *p = line; *p && nf < 7; p++) if (*p == '\t') { *p = 0; f[nf++] = p + 1; }
    if (nf != 7 || !f[0][0] || f[0][1]) return "malformed manifest line";
    char t = f[0][0];
    u32 mode = 0, size = 0;
    long mtime = 0;
    for (char *p = f[1]; *p; p++) { if (*p < '0' || *p > '7') return "bad mode"; mode = mode * 8 + (u32)(*p - '0'); }
    for (char *p = f[2]; *p; p++) { if (*p < '0' || *p > '9') return "bad size"; size = size * 10 + (u32)(*p - '0'); }
    for (char *p = f[3]; *p; p++) { if (*p < '0' || *p > '9') return "bad time"; mtime = mtime * 10 + (*p - '0'); }
    char *path = f[4];
    size_t pl = slen(path);
    if (!pl || path[0] == '/' || pl > 300) return "bad path";
    for (size_t i = 0; i < pl; i++)
        if ((path[i] == '.' && path[i + 1] == '.' && (i == 0 || path[i - 1] == '/') && (path[i + 2] == '/' || !path[i + 2]))) return "path with ..";
    if (n_ents >= CTX_ENTRIES || n_pool + pl + 1 > CTX_POOL) return "manifest too large";
    char rel[320];
    const char *leaf;
    long dfd = ctx_parent(m, path, rel, sizeof rel, &leaf);   /* every object is made relative to its directory's descriptor */
    if (dfd < 0) return "parent directory missing or not a directory";
    const char *err = NULL;
    struct cent *e = &cents[n_ents];
    mzero(e, sizeof *e);
    e->mount = (u8)mi; e->size = size;
    mcopy(cpool + n_pool, path, pl + 1); e->path_off = n_pool; n_pool += (u32)pl + 1;
    if (t == 'd') {
        long rc = SYS3(SYS_MKDIRAT, dfd, leaf, 0700);
        long fd = rc < 0 && rc != -17 ? rc : SYS4(SYS_OPENAT, dfd, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC, 0);
        if (fd < 0) err = "mkdir failed";
        else { SYS2(SYS_FCHMOD, fd, mode); SYS1(SYS_CLOSE, fd); }
    } else if (t == 'l') {
        if (SYS3(SYS_SYMLINKAT, f[5], dfd, leaf) < 0) err = "symlink failed";
    } else if (t == 'f') {
        u32 want = (size + CTX_CHUNK - 1) / CTX_CHUNK, got = 0;
        const char *c = f[6];
        if (n_chunks + want > CTX_CHUNKS) err = "too many chunks";
        e->chunk0 = n_chunks;
        while (!err && *c) {
            if (got >= want || slen(c) < 64) { err = "chunk list does not match the size"; break; }
            for (int i = 0; i < 32 && !err; i++) { int b = hex2(c + 2 * i); if (b < 0) err = "bad chunk hash"; else chash[(size_t)(n_chunks + got) * 32 + (size_t)i] = (u8)b; }
            if (err) break;
            c += 64; got++;
            if (*c == ',') c++; else if (*c) err = "bad chunk list";
        }
        if (!err && got != want) err = "chunk list does not match the size";
        long fd = err ? -1 : SYS4(SYS_OPENAT, dfd, leaf, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (!err && fd < 0) err = "create failed";
        if (!err) {
            e->nchunks = got; n_chunks += got;
            if (size) {
                e->state = 1;
                if (ctx_cmd("lazy", (unsigned long)fd, size, n_ents + 1, NULL, 0) < 0) err = "the kernel refused a lazy file (/dev/ctxfs)";
                else m->bytes += size;
            } else e->state = 2;
            if (!err) {
                long ts[4] = { mtime, 0, mtime, 0 };          /* the host's times: git and make compare them */
                SYS2(SYS_FCHMOD, fd, mode);
                SYS4(SYS_UTIMENSAT, fd, 0, ts, 0);
                m->files++;
            }
        }
        if (fd >= 0) SYS1(SYS_CLOSE, fd);
    } else err = "unknown entry type";
    SYS1(SYS_CLOSE, dfd);
    if (err) return err;
    n_ents++; m->last = n_ents;
    return NULL;
}

static void op_ctx_begin(const struct req *r) {
    if (!r->cmd || !ctx_name_ok(r->cmd)) return bad(r, "bad mount name");
    if (!ctx_init()) return fail(r, "ENOMEM", "no memory for the context tables", -12);
    if (ctx_find(r->cmd)) return fail(r, "EEXIST", "a mount of that name exists", -17);
    int mi = -1;
    for (int i = 0; i < CTX_MOUNTS; i++) if (!cmounts[i].used) { mi = i; break; }
    if (mi < 0) return fail(r, "EAGAIN", "too many context mounts", -11);
    if (ctx_fd < 0) {
        ctx_fd = SYS2(SYS_OPEN, "/dev/ctxfs", O_RDWR | O_CLOEXEC);
        if (ctx_fd < 0) return fail(r, "ENODEV", "the kernel has no /dev/ctxfs", ctx_fd);
    }
    if (!ctx_tmpfs) {                                           /* a tmpfs holds the lazy files whatever the root is; once, or it would hide the earlier mounts */
        SYS2(SYS_MKDIR, "/ctx", 0755);
        long mrc = SYS5(SYS_MOUNT, "tmpfs", "/ctx", "tmpfs", 0, 0);
        if (mrc < 0) return fail(r, NULL, "mounting a tmpfs on /ctx failed", mrc);
        ctx_tmpfs = 1;
    }
    struct cmount *m = &cmounts[mi];
    mzero(m, sizeof *m);
    m->used = 1; m->first = m->last = n_ents;
    mcopy(m->name, r->cmd, slen(r->cmd) + 1);
    m->root[0] = 0; cat(m->root, sizeof m->root, "/ctx/"); cat(m->root, sizeof m->root, r->cmd);
    long rc = SYS2(SYS_MKDIR, m->root, 0755);
    if (rc < 0 && rc != -17) { m->used = 0; return fail(r, NULL, "mkdir failed", rc); }
    sha_update(&m->run, "coal-ctx-1\n", 11);
    ok_begin(r); put_kv_str("root", m->root, slen(m->root)); put('}');
    send_out();
}

static void op_ctx_add(const struct req *r) {
    struct cmount *m = r->cmd ? ctx_find(r->cmd) : NULL;
    if (!m || m->ended) return bad(r, "no such open mount");
    if (!r->data) return bad(r, "missing data");
    long n = b64_decode((char *)r->data, r->data_len);
    if (n <= 0 || ((char *)r->data)[n - 1] != '\n') return bad(r, "manifest data must be whole lines");
    char *d = (char *)r->data;
    sha_update(&m->run, d, (size_t)n);
    int mi = (int)(m - cmounts);
    size_t i = 0;
    while (i < (size_t)n) {
        size_t j = i;
        while (d[j] != '\n') j++;
        d[j] = 0;
        const char *err = ctx_line(m, mi, d + i);
        if (err) { m->bad++; return fail(r, "EINVAL", err, -22); }
        i = j + 1;
    }
    ok_begin(r); put_kv_num("entries", (long)(m->last - m->first)); put('}');
    send_out();
}

static void op_ctx_end(const struct req *r) {
    struct cmount *m = r->cmd ? ctx_find(r->cmd) : NULL;
    if (!m || m->ended) return bad(r, "no such open mount");
    if (!r->path || slen(r->path) != 64) return bad(r, "path must carry the root id the host claims");
    struct sha c = m->run;
    sha_hex(&c, m->root_hex);
    if (!seq(m->root_hex, r->path)) { m->bad++; return fail(r, "EBADMSG", "the manifest received does not hash to the root the host claims", -74); }
    m->ended = 1;
    char x[160] = " root=";
    cat(x, sizeof x, m->root_hex); cat(x, sizeof x, " files="); { char nb[24]; fmt_u64(nb, m->files); cat(x, sizeof x, nb); }
    cat(x, sizeof x, " bytes="); { char nb[24]; fmt_u64(nb, m->bytes); cat(x, sizeof x, nb); }
    audit_x("ctx.mounted", r->id, NULL, 0, NULL, 0, x);
    ok_begin(r); put_kv_str("root_id", m->root_hex, 64); put_kv_num("files", m->files); put_kv_num("bytes", (long)m->bytes);
    put_kv_str("root", m->root, slen(m->root)); put('}');
    send_out();
}

static void ctx_need(struct cpend *p, u32 chunk) {
    struct cent *e = &cents[p->ent];
    u32 off = chunk * CTX_CHUNK, len = e->size - off < CTX_CHUNK ? e->size - off : CTX_CHUNK;
    char hx[65];
    ctx_hex(chash + (size_t)(e->chunk0 + chunk) * 32, hx);
    p->flight[p->nflight++] = chunk;
    for (int i = 0; i < CTX_PENDING; i++)           /* a hash that is on its way already is not asked for twice */
        for (int k = 0; cpend[i].used && k < cpend[i].nflight; k++) {
            if (&cpend[i] == p && k == p->nflight - 1) continue;
            if (!mcmp(chash + (size_t)(cents[cpend[i].ent].chunk0 + cpend[i].flight[k]) * 32, chash + (size_t)(e->chunk0 + chunk) * 32, 32)) return;
        }
    event_begin("ctx.need"); put_kv_str("mount", cmounts[e->mount].name, slen(cmounts[e->mount].name));
    put_kv_str("sha", hx, 64); put_kv_num("size", len); put('}');
    send_out();
}

static void ctx_refill(struct cpend *p) {
    struct cent *e = &cents[p->ent];
    while (p->nflight < CTX_WINDOW && p->next < e->nchunks) ctx_need(p, p->next++);
}

/* ctx.resend: asks again for every chunk that is on its way. The host of a copied VM is on a new link and never saw the
 * events that asked for them; without this the opens would wait for the timeout and fail. */
static void op_ctx_resend(const struct req *r) {
    int had[CTX_PENDING], n = 0;
    for (int k = 0; k < CTX_PENDING; k++) { had[k] = cpend[k].used ? cpend[k].nflight : 0; cpend[k].nflight = 0; }
    for (int k = 0; k < CTX_PENDING; k++) {
        if (!cpend[k].used) continue;
        cpend[k].deadline = now_ms() + CTX_TIMEOUT_MS;
        for (int i = 0; i < had[k]; i++, n++) ctx_need(&cpend[k], cpend[k].flight[i]);
    }
    ok_begin(r); put_kv_num("chunks", n); put('}');
    send_out();
}

static void ctx_finish(struct cpend *p, int ok) {
    struct cent *e = &cents[p->ent];
    ctx_cmd("done", p->ent + 1, ok ? 0 : (unsigned long)p->err, (unsigned long)-1, NULL, 0);
    if (ok) e->state = 2; else cmounts[e->mount].bad++;
    char x[160] = "", nb[24];
    sha_field(x, sizeof x, "path", ctx_path(p->ent), slen(ctx_path(p->ent)));
    cat(x, sizeof x, " size="); fmt_u64(nb, e->size); cat(x, sizeof x, nb);
    char id[24]; fmt_u(id, p->ent + 1);
    if (!ok) { cat(x, sizeof x, " reason="); cat(x, sizeof x, p->why ? p->why : "timeout"); }
    audit_x(ok ? "ctx.fetch" : p->why ? "ctx.refused" : "ctx.fetch.bad", id, NULL, 0, NULL, 0, x);
    p->used = 0;
}

/* The kernel has requests (tokens) for lazy files that were opened. */
static void ctx_service(void) {
    char buf[128];
    long n = SYS3(SYS_READ, ctx_fd, buf, sizeof buf);
    for (long i = 0; i < n;) {
        u32 tok = 0;
        while (i < n && buf[i] != '\n') tok = tok * 10 + (u32)(buf[i++] - '0');
        i++;
        if (!tok || tok > n_ents) continue;
        struct cent *e = &cents[tok - 1];
        struct cpend *p = NULL;
        for (int k = 0; k < CTX_PENDING; k++) if (!cpend[k].used) { p = &cpend[k]; break; }
        if (!p || e->state != 1) { ctx_cmd("done", tok, e->state == 2 ? 0 : 11, (unsigned long)-1, NULL, 0); continue; }
        mzero(p, sizeof *p);
        p->err = 5;                                      /* EIO unless the host says why */
        p->used = 1; p->ent = tok - 1; p->remaining = e->nchunks; p->deadline = now_ms() + CTX_TIMEOUT_MS;
        ctx_refill(p);
    }
}

static int ctx_pending_free(void) {
    for (int k = 0; k < CTX_PENDING; k++) if (!cpend[k].used) return 1;
    return 0;
}

static long ctx_next_deadline(void) {
    long d = 0;
    for (int k = 0; k < CTX_PENDING; k++) if (cpend[k].used && (!d || cpend[k].deadline < d)) d = cpend[k].deadline;
    return d;
}

static void ctx_check_deadlines(long now) {
    for (int k = 0; k < CTX_PENDING; k++) if (cpend[k].used && now >= cpend[k].deadline) ctx_finish(&cpend[k], 0);
}

/* ctx.data: one chunk, as the host sends it. Accepted only if its sha256 is that of a chunk that is in flight. */
static void op_ctx_data(const struct req *r) {
    if (!cents || !r->data) return bad(r, "missing data");
    long n = b64_decode((char *)r->data, r->data_len);
    if (n <= 0 || n > CTX_CHUNK) return bad(r, "bad chunk size");
    struct sha c; u8 want[32]; char hx[65];
    mzero(&c, sizeof c); sha_update(&c, r->data, (size_t)n); sha_hex(&c, hx);
    for (int i = 0; i < 32; i++) want[i] = (u8)hex2(hx + 2 * i);
    int hits = 0;
    ok_begin(r);
    put_kv_str("sha", hx, 64);
    for (int k = 0; k < CTX_PENDING; k++) {
        struct cpend *p = &cpend[k];
        if (!p->used) continue;
        struct cent *e = &cents[p->ent];
        for (int f = 0; f < p->nflight; f++) {
            u32 ch = p->flight[f];
            if (mcmp(chash + (size_t)(e->chunk0 + ch) * 32, want, 32)) continue;
            u32 off = ch * CTX_CHUNK, len = e->size - off < CTX_CHUNK ? e->size - off : CTX_CHUNK;
            if (len != (u32)n) continue;
            if (ctx_cmd("fill", p->ent + 1, off, (unsigned long)n, r->data, (size_t)n) < 0) p->failed = 1;
            p->flight[f--] = p->flight[--p->nflight];
            p->remaining--; hits++;
        }
    }
    if (!hits) { ctx_bad_data++; last_ok = 0; begin(r); puts_(",\"ok\":false,\"error\":{\"code\":\"EINVAL\",\"errno\":22,\"message\":\"no file is waiting for this chunk\"}}"); send_out(); return; }
    put_kv_num("matched", hits); put('}');
    send_out();
    for (int k = 0; k < CTX_PENDING; k++) {
        struct cpend *p = &cpend[k];
        if (!p->used) continue;
        if (!p->remaining) ctx_finish(p, !p->failed); else if (p->failed) ctx_finish(p, 0); else ctx_refill(p);
    }
}

/* ctx.refuse: the host will not send a chunk (the file changed since the mount, it is not served, it cannot be read). The files
 * waiting for it fail at once with the error the host names (mode: errno; stream: a one-word reason for the audit line). */
static void op_ctx_refuse(const struct req *r) {
    static const char *const reasons[] = { "changed", "denied", "unreadable", "unknown" };
    if (!cents || !r->path || slen(r->path) != 64) return bad(r, "path must be the sha256 of the chunk");
    u8 want[32];
    for (int i = 0; i < 32; i++) { int b = hex2(r->path + 2 * i); if (b < 0) return bad(r, "bad sha256"); want[i] = (u8)b; }
    const char *why = "unreadable";
    for (size_t k = 0; r->stream && k < sizeof reasons / sizeof reasons[0]; k++) if (seq(r->stream, reasons[k])) why = reasons[k];
    long err = r->mode > 0 && r->mode < 200 ? r->mode : 5;
    int n = 0;
    for (int k = 0; k < CTX_PENDING; k++) {
        struct cpend *p = &cpend[k];
        if (!p->used) continue;
        struct cent *e = &cents[p->ent];
        for (int f = 0; f < p->nflight; f++)
            if (!mcmp(chash + (size_t)(e->chunk0 + p->flight[f]) * 32, want, 32)) { p->err = (int)err; p->why = why; ctx_finish(p, 0); n++; break; }
    }
    ok_begin(r); put_kv_num("refused", n); put('}');
    send_out();
}

static void op_ctx_status(const struct req *r) {
    struct cmount *m = r->cmd ? ctx_find(r->cmd) : NULL;
    if (!m) return bad(r, "no such mount");
    u32 nf = 0; unsigned long long fb = 0;
    ok_begin(r);
    put_kv_str("root_id", m->root_hex, slen(m->root_hex)); put_kv_num("files", m->files); put_kv_num("bytes", (long)m->bytes);
    puts_(",\"fetched\":[");
    for (u32 e = m->first; e < m->last; e++) {
        if (cents[e].state != 2 || !cents[e].size) continue;
        if (nf++) put(',');
        put('"'); put_jstr(ctx_path(e), slen(ctx_path(e))); put('"');
        fb += cents[e].size;
    }
    puts_("]"); put_kv_num("fetched_files", nf); put_kv_num("fetched_bytes", (long)fb); put_kv_num("bad", m->bad);
    put('}');
    send_out();
}

static const struct { const char *op; void (*fn)(const struct req *); } ops[] = {
    { "exec", op_exec }, { "spawn", op_spawn }, { "cancel", op_cancel },
    { "job.poll", op_job_poll }, { "job.wait", op_job_wait }, { "job.tail", op_job_tail },
    { "job.signal", op_job_signal }, { "job.list", op_job_list }, { "job.release", op_job_release },
    { "fs.stat", op_fs_stat }, { "fs.read", op_fs_read }, { "fs.write", op_fs_write },
    { "fs.list", op_fs_list }, { "fs.hash", op_fs_hash }, { "fs.mkdir", op_fs_mkdir }, { "fs.remove", op_fs_remove },
    { "sys.ps", op_sys_ps }, { "sys.info", op_sys_info },
    { "ctx.begin", op_ctx_begin }, { "ctx.add", op_ctx_add }, { "ctx.end", op_ctx_end },
    { "ctx.data", op_ctx_data }, { "ctx.refuse", op_ctx_refuse }, { "ctx.status", op_ctx_status },
    { "ctx.resend", op_ctx_resend },
};

/* What a replay needs to check a request that changes guest state, without the host: the request line carries sha256 of the
 * path, the command and the data field as received, sizes and flags; a ".done" line follows when the operation returned,
 * with whether it succeeded. Reads leave only the plain line. An exec's result is on its exec.done line, a finished
 * background job on its job.exit line. */
static int mutating_op(const char *op) {
    return seq(op, "exec") || seq(op, "spawn") || seq(op, "cancel") || seq(op, "job.signal") || seq(op, "job.release") ||
           seq(op, "fs.write") || seq(op, "fs.mkdir") || seq(op, "fs.remove") || seq(op, "ctx.begin") ||
           seq(op, "ctx.add") || seq(op, "ctx.end") || seq(op, "ctx.data") || seq(op, "ctx.refuse");
}

static void sha_field(char *x, size_t cap, const char *name, const void *p, size_t n) {
    struct sha c; char hx[65];
    mzero(&c, sizeof c); sha_update(&c, p, n); sha_hex(&c, hx);
    cat(x, cap, " "); cat(x, cap, name); cat(x, cap, "="); cat(x, cap, hx);
}

static void num_field(char *x, size_t cap, const char *name, unsigned long long v) {
    char num[24];
    fmt_u64(num, v);
    cat(x, cap, " "); cat(x, cap, name); cat(x, cap, "="); cat(x, cap, num);
}

static void audit_request(const struct req *r) {
    char x[448] = "";
    if (mutating_op(r->op)) {
        if (r->path) sha_field(x, sizeof x, "path", r->path, slen(r->path));
        if (r->cmd) sha_field(x, sizeof x, "cmd", r->cmd, slen(r->cmd));
        if (r->data) { sha_field(x, sizeof x, "data", r->data, r->data_len); num_field(x, sizeof x, "dlen", r->data_len); }
        if (r->job_id >= 0) num_field(x, sizeof x, "job", (unsigned long long)r->job_id);
        if (r->sig >= 0) num_field(x, sizeof x, "sig", (unsigned long long)r->sig);
        if (r->mode >= 0 && seq(r->op, "fs.write")) num_field(x, sizeof x, "mode", (unsigned long long)r->mode);
        if (r->append) cat(x, sizeof x, " append=1");
        if (r->more) cat(x, sizeof x, " more=1");
    }
    audit_x(r->op, r->id, NULL, 0, NULL, 0, x);
}

static void audit_done(const struct req *r) {
    char kind[40] = "";
    if (!audit_on || !mutating_op(r->op) || seq(r->op, "exec")) return;
    cat(kind, sizeof kind, r->op); cat(kind, sizeof kind, ".done");
    audit_x(kind, r->id, "ok", (unsigned long long)last_ok, NULL, 0, NULL);
}

static void dispatch(char *payload, size_t len) {
    struct req r;
    if (parse_req(payload, len, &r) < 0) { fail(&r, "bad_request", parse_err, 0); return; }
    if (!r.op) { bad(&r, "missing op"); return; }
    if (audit_on && !seq(r.op, "ping")) audit_request(&r);
    if (seq(r.op, "ping")) { ok_begin(&r); puts_(",\"pong\":true}"); send_out(); return; }
    if (seq(r.op, "hello")) { ok_begin(&r); put_hello(); put('}'); send_out(); return; }
    for (size_t i = 0; i < sizeof ops / sizeof ops[0]; i++)
        if (seq(r.op, ops[i].op)) { ops[i].fn(&r); audit_done(&r); return; }
    fail(&r, "unknown_op", "unknown op", 0);
}

/* --- Main loop -------------------------------------------------------------------- */

static u8 rx[MAX_FRAME + 8] __attribute__((aligned(8)));     /* plain_end reads whole aligned words: all inside */
static size_t rx_len;
static long rx_deadline;                 /* a partial frame is dropped if it stalls this long; 0 = none */
static int resync;                       /* discarding input until the line has been quiet for RESYNC_QUIET_MS */

/* Linux builds the old frame (returning through sigreturn) unless SA_SIGINFO is set; Coal always builds the rt frame. */
static int chld_r = -1, chld_w = -1;

static void on_sigchld(int sig) {
    char c = 1;
    (void)sig;
    SYS3(SYS_WRITE, chld_w, &c, 1);
}

__attribute__((naked)) static void sigreturn_trampoline(void) {
    __asm__ volatile ("movl $15, %eax\n\tsyscall");
}

/* A virtio port wakes a poller once for a whole piece of a large frame when it is told how much is missing: the host
 * delivers 4 KiB at a time, and a wake-up for each was half of the cost of an upload. Other links have no such call. A
 * recorded link sends no more than it has credit for, so nothing may wait for more there. */
#define HVC_IOC_RCVLOWAT 0x4801
#define RX_WAIT_MIN      8192
#define RX_WAIT_MAX      65536
static size_t rx_want = 1;

static void want_input(size_t n) {
    static int no_lowat;
    n = n < RX_WAIT_MIN ? 1 : n > RX_WAIT_MAX ? RX_WAIT_MAX : n;
    if (n == rx_want || no_lowat || rx_credit || vsock_lfd >= 0) return;
    if (SYS3(SYS_IOCTL, 0, HVC_IOC_RCVLOWAT, n) < 0) { no_lowat = 1; return; }
    rx_want = n;
}

static void link_error(const char *msg) {
    event_begin("link_error");
    put_kv_str("message", msg, slen(msg));
    put('}');
    send_out();
}

static void start_resync(const char *msg) {
    link_error(msg);
    resync = 1;
    rx_len = 0;
    want_input(1);
    rx_deadline = now_ms() + RESYNC_QUIET_MS;
}

static void send_hello(void);

/* Takes what the link has and runs every complete frame. */
static void link_input(void) {
    long room = (long)(MAX_FRAME + 5 - rx_len);
    if (rx_credit && room > 4096) room = 4096;     /* a few bytes at a time come there: a small read takes the short way */
    size_t missing = 1;
    long n = SYS3(SYS_READ, 0, rx + rx_len, room);
    if (n <= 0 && vsock_lfd >= 0) {            /* the host went away: wait for the next connection */
        if (vsock_accept() < 0) msleep(10);
        rx_len = 0; rx_deadline = 0; resync = 0;
        send_hello();
        return;
    }
    if (n <= 0) { msleep(10); return; }        /* nothing there, or no carrier yet */
    if (rx_credit) { event_begin("rx"); put_kv_num("n", n); put('}'); send_out(); }
    if (resync) { rx_deadline = now_ms() + RESYNC_QUIET_MS; return; }
    rx_len += (size_t)n;
    while (rx_len >= 4) {
        u32 len = (u32)rx[0] | (u32)rx[1] << 8 | (u32)rx[2] << 16 | (u32)rx[3] << 24;
        if (len > MAX_FRAME) return start_resync("frame too large");
        if (rx_len < 4 + (size_t)len) { missing = 4 + (size_t)len - rx_len; break; }
        u8 next = rx[4 + len];
        rx[4 + len] = 0;                       /* the parser wants a terminated string */
        if (len) dispatch((char *)rx + 4, len);
        rx[4 + len] = next;
        mcopy(rx, rx + 4 + len, rx_len - 4 - len);
        rx_len -= 4 + len;
    }
    rx_deadline = rx_len ? now_ms() + FRAME_TIMEOUT_MS : 0;
    want_input(missing);
}

static void clean_spill_dir(void) {
    long rc = SYS2(SYS_MKDIR, spill_dir, 0700);           /* command output is root's alone */
    if (rc < 0 && rc != -17) return;
    long fd = SYS2(SYS_OPEN, spill_dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return;
    char path[128];
    for (int pass = 0; pass < 1000; pass++) {          /* unlinking moves entries: rescan until empty */
        long n = SYS3(SYS_GETDENTS64, fd, dent_buf, sizeof dent_buf), removed = 0;
        if (n <= 0) break;
        for (long off = 0; off < n; ) {
            struct dirent64 *d = (struct dirent64 *)(dent_buf + off);
            off += d->d_reclen;
            if (seq(d->d_name, ".") || seq(d->d_name, "..") || slen(d->d_name) > 40) continue;
            path[0] = 0;
            cat(path, sizeof path, spill_dir); cat(path, sizeof path, "/"); cat(path, sizeof path, d->d_name);
            removed += SYS1(SYS_UNLINK, path) == 0;
        }
        SYS3(SYS_LSEEK, fd, 0, 0);
        if (!removed) break;
    }
    SYS1(SYS_CLOSE, fd);
}

static void send_hello(void) {
    event_begin("hello");
    put_hello();
    put('}');
    send_out();
}

int main(int argc, char **argv) {
    const char *dev = argc > 1 && argv && argv[1] ? argv[1] : NULL;
    if (argc > 2 && argv[2]) spill_dir = argv[2];
    if (link_open(dev) < 0) return 1;

    int p[2];
    if (SYS2(SYS_PIPE2, p, O_NONBLOCK | O_CLOEXEC) < 0) return 1;
    chld_r = p[0]; chld_w = p[1];
    struct ksigaction sa = { on_sigchld, SA_SIGINFO | SA_RESTORER, sigreturn_trampoline, 0 };
    SYS4(SYS_RT_SIGACTION, SIGCHLD, &sa, 0, 8);
    clean_spill_dir();

    send_hello();

    for (;;) {
        struct pollfd fds[3 + 2 * MAX_JOBS];
        struct job *ojob[2 + 2 * MAX_JOBS];
        struct stream *ostream[2 + 2 * MAX_JOBS];
        int nfds = 0;
        long now = now_ms(), timeout = -1, d = next_deadline();

        fds[nfds] = (struct pollfd){ 0, POLLIN, 0 }; ojob[nfds++] = NULL;
        fds[nfds] = (struct pollfd){ chld_r, POLLIN, 0 }; ojob[nfds++] = NULL;
        for (int i = 0; i < MAX_JOBS; i++) {
            if (jobs[i].state != J_RUN || !jobs[i].exec) continue;
            for (int k = 0; k < 2; k++)
                if (jobs[i].s[k].fd >= 0) {
                    fds[nfds] = (struct pollfd){ jobs[i].s[k].fd, POLLIN, 0 };
                    ojob[nfds] = &jobs[i];
                    ostream[nfds++] = &jobs[i].s[k];
                }
        }
        int nstream = nfds, ctx_i = -1;
        if (ctx_fd >= 0 && ctx_pending_free()) { ctx_i = nfds; fds[nfds] = (struct pollfd){ (int)ctx_fd, POLLIN, 0 }; ojob[nfds++] = NULL; }
        long cd = ctx_next_deadline();
        if (cd && (!d || cd < d)) d = cd;
        if (d) timeout = d > now ? d - now : 0;
        if (rx_deadline && (timeout < 0 || rx_deadline - now < timeout))
            timeout = rx_deadline > now ? rx_deadline - now : 0;
        for (int i = 0; i < MAX_JOBS; i++)       /* safety net: a lost SIGCHLD must not hang a job */
            if (jobs[i].state == J_RUN && (timeout < 0 || timeout > 1000)) timeout = 1000;

        long ready = SYS3(SYS_POLL, fds, nfds, timeout);
        now = now_ms();

        if (ready > 0) {
            char junk[64];
            if (fds[1].revents) while (SYS3(SYS_READ, chld_r, junk, sizeof junk) > 0) { }
            if (ctx_i >= 0 && fds[ctx_i].revents) ctx_service();
            for (int i = 2; i < nstream; i++) {
                static char chunk[4096];
                if (!fds[i].revents) continue;
                long n = SYS3(SYS_READ, ostream[i]->fd, chunk, sizeof chunk);
                if (n > 0) {
                    stream_add(ojob[i], ostream[i], chunk, (u32)n);
                } else {
                    SYS1(SYS_CLOSE, ostream[i]->fd);
                    ostream[i]->fd = -1;
                }
            }
        }
        reap_children();
        check_deadlines(now);
        ctx_check_deadlines(now);
        if (rx_deadline && now >= rx_deadline && rx_want > 1) {
            want_input(1);                      /* less than that may have come: one more look before the frame is given up */
            rx_deadline = now + RESYNC_QUIET_MS;
        } else if (rx_deadline && now >= rx_deadline) {
            if (resync) resync = 0;
            else link_error("incomplete frame dropped");
            rx_len = 0; rx_deadline = 0;
        }
        if (ready > 0 && fds[0].revents) link_input();
    }
}
