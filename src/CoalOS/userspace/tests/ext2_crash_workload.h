/* Seeded workload for the ext2 crash-consistency suite: rounds of create, write, truncate, rename and unlink with
 * an fsync at the end of each round. The includer provides the wl_* primitives; the same source runs in the guest
 * (ext2_crash.c) and in the host harness (tools/ext2host/crash.c).
 *
 * Events on the output, one per line, tell the checker what each round did to the tracked files:
 *   C round path len crc seed   the file now has this content (created); seed generates the bytes (ext2_crash_gen.h)
 *   T round path len crc oldlen   truncated to len (crc is that of the new content). While the truncate is on its way
 *                          the old length may show with anything beyond the first len bytes (zeros, or the old data)
 *   U round path           unlinked
 *   M round from to        renamed
 *   D round                the fsyncs of the round have returned
 * Round `rounds` is empty: it only writes the marker block that proves the previous round finished.
 * A marker block (WL_MAGIC and the round number) is written to ROOT/.mark at the end of every round, before the
 * fsyncs. Once the marker of round n+1 is on the disk, every fsync of round n has returned.
 *
 * With wl_midsync = N the workload also calls wl_sync() after about one write() in N and one operation in N, from a
 * random stream of its own (the operations and the events are the same as without it). That is what the kernel's
 * flush thread does to a file somebody is in the middle of writing, at points a test can repeat. */
#ifndef EXT2_CRASH_WORKLOAD_H
#define EXT2_CRASH_WORKLOAD_H

#include "ext2_crash_gen.h"

#define WL_O_WRONLY 01
#define WL_O_RDWR   02
#define WL_O_CREAT  0100
#define WL_O_TRUNC  01000
#define WL_MAGIC    "@@COALMARK@@"
#define WL_DIRS     4
#define WL_MAXF     48
#define WL_MAXFD    16

struct wl_file {
    char path[96];
    unsigned seed;
    long len, orig;                 /* current length; bytes up to orig come from the generator, the rest are zeros */
    int alive;
};

static unsigned long long wl_rng_state, wl_sync_state;
static unsigned wl_midsync;

static void wl_maybe_sync(void) {
    if (!wl_midsync) return;
    wl_sync_state ^= wl_sync_state << 13;
    wl_sync_state ^= wl_sync_state >> 7;
    wl_sync_state ^= wl_sync_state << 17;
    if ((unsigned)((wl_sync_state >> 11) % wl_midsync) == 0) wl_sync();
}

static unsigned wl_rnd(unsigned n) {
    wl_rng_state ^= wl_rng_state << 13;
    wl_rng_state ^= wl_rng_state >> 7;
    wl_rng_state ^= wl_rng_state << 17;
    return (unsigned)((wl_rng_state >> 11) % n);
}

static unsigned char wl_byte(const struct wl_file *f, long i) {
    return wl_gen_byte(f->seed, f->orig, i);
}

static unsigned wl_crc(const struct wl_file *f, long len) {
    unsigned h = 2166136261u;

    for (long i = 0; i < len; i++) h = (h ^ wl_byte(f, i)) * 16777619u;
    return h;
}

static long wl_len_pick(void) {
    switch (wl_rnd(8)) {
    case 0: return 0;
    case 1: case 2: return 1 + wl_rnd(300);
    case 3: return 4090 + wl_rnd(20);                /* around the block edge */
    case 4: return 12 * 4096 - 5 + wl_rnd(10);       /* around the direct/indirect edge */
    case 5: case 6: return 1 + wl_rnd(60000);
    default: return 40000 + wl_rnd(400000);
    }
}

static int wl_write_all(int fd, const struct wl_file *f) {
    static unsigned char buf[16384];

    for (long off = 0; off < f->len; ) {
        long want = (long)(1 + wl_rnd(sizeof buf)), n = f->len - off < want ? f->len - off : want;

        for (long i = 0; i < n; i++) buf[i] = wl_byte(f, off + i);
        if (wl_pwrite(fd, buf, (unsigned long)n, off) != n) return -1;
        off += n;
        wl_maybe_sync();
    }
    return 0;
}

static void wl_path(char *out, const char *root, unsigned dir, const char *name, unsigned n) {
    wl_fmt(out, 96, "%s/d%u/%s%u", root, dir, name, n);
}

/* The workload. root must exist and be empty. Returns the number of failed system calls. */
static int wl_run(const char *root, unsigned seed, unsigned rounds) {
    struct wl_file files[WL_MAXF];
    int fds[WL_MAXFD], nfd, nfiles = 0, bad = 0;
    unsigned counter = 0, noise = 0;
    char p[96], q[96], mark[4096];

    wl_rng_state = 88172645463325252ull ^ ((unsigned long long)seed * 0x9e3779b97f4a7c15ull);
    wl_sync_state = wl_rng_state ^ 0x5851f42d4c957f2dull;
    for (int i = 0; i < 4; i++) wl_rnd(2);
    for (unsigned d = 0; d < WL_DIRS; d++) {
        wl_fmt(p, sizeof p, "%s/d%u", root, d);
        bad += wl_mkdir(p, 0755) != 0;
    }
    for (unsigned r = 0; r <= rounds; r++) {
        unsigned nops = r == rounds ? 0 : 3 + wl_rnd(5);

        nfd = 0;
        for (unsigned k = 0; k < nops; k++) {
            unsigned op = wl_rnd(12);

            wl_maybe_sync();
            if (op <= 3 && nfiles < WL_MAXF && nfd < WL_MAXFD) {                 /* new durable file */
                struct wl_file *f = &files[nfiles];
                int fd;

                wl_path(f->path, root, wl_rnd(WL_DIRS), "f", counter++);
                f->seed = wl_rnd(1u << 30);
                f->len = f->orig = wl_len_pick();
                f->alive = 1;
                fd = wl_open(f->path, WL_O_RDWR | WL_O_CREAT | WL_O_TRUNC, 0644);
                if (fd < 0 || wl_write_all(fd, f)) { bad++; continue; }
                fds[nfd++] = fd;
                nfiles++;
                wl_emit("C %u %s %ld %08x %u\n", r, f->path, f->len, wl_crc(f, f->len), f->seed);
            } else if (op == 4 || op == 5) {                                       /* unlink */
                struct wl_file *f = nfiles ? &files[wl_rnd(nfiles)] : 0;

                if (!f || !f->alive) continue;
                if (wl_unlink(f->path)) { bad++; continue; }
                f->alive = 0;
                wl_emit("U %u %s\n", r, f->path);
            } else if (op == 6 || op == 7) {                                       /* rename, maybe across directories */
                struct wl_file *f = nfiles ? &files[wl_rnd(nfiles)] : 0;

                if (!f || !f->alive) continue;
                wl_path(q, root, wl_rnd(WL_DIRS), "m", counter++);
                if (wl_rename(f->path, q)) { bad++; continue; }
                wl_emit("M %u %s %s\n", r, f->path, q);
                wl_fmt(f->path, sizeof f->path, "%s", q);
            } else if (op == 8 && nfd < WL_MAXFD) {                                /* truncate */
                struct wl_file *f = nfiles ? &files[wl_rnd(nfiles)] : 0;
                long oldlen;
                int fd;

                if (!f || !f->alive) continue;
                fd = wl_open(f->path, WL_O_RDWR, 0);
                if (fd < 0) { bad++; continue; }
                oldlen = f->len;
                f->len = wl_rnd(3) == 0 ? f->len + wl_rnd(20000) : (long)wl_rnd((unsigned)f->len + 1);
                if (f->len > f->orig && wl_rnd(2)) f->len = f->orig;
                if (f->len < f->orig) f->orig = f->len;                            /* what lies beyond reads as zeros */
                if (wl_ftruncate(fd, f->len)) { bad++; wl_close(fd); continue; }
                fds[nfd++] = fd;
                wl_emit("T %u %s %ld %08x %ld\n", r, f->path, f->len, wl_crc(f, f->len), oldlen);
            } else if (op == 9) {                                                  /* noise: a file nobody fsyncs */
                static const unsigned char junk[3000] = { 1 };
                int fd;

                wl_path(p, root, wl_rnd(WL_DIRS), "n", noise++);
                fd = wl_open(p, WL_O_WRONLY | WL_O_CREAT | WL_O_TRUNC, 0644);
                if (fd >= 0) { wl_pwrite(fd, junk, 1 + wl_rnd(sizeof junk), 0); wl_close(fd); }
            } else if (op == 10 && noise) {                                        /* noise: remove or link one */
                wl_path(p, root, wl_rnd(WL_DIRS), "n", wl_rnd(noise));
                if (wl_rnd(2)) wl_unlink(p);
                else { wl_path(q, root, wl_rnd(WL_DIRS), "l", counter++); wl_link(p, q); }
            } else if (op == 11) {                                                 /* noise: directories */
                wl_fmt(p, sizeof p, "%s/d%u/sub%u", root, wl_rnd(WL_DIRS), wl_rnd(4));
                if (wl_mkdir(p, 0755) == 0 && wl_rnd(2)) wl_rmdir(p);
                else if (wl_rnd(2)) wl_rmdir(p);
            }
        }
        for (unsigned i = 0; i < sizeof mark; i++) mark[i] = WL_MAGIC[i % (sizeof WL_MAGIC - 1)];
        wl_fmt(mark, 40, "%s %08u", WL_MAGIC, r);
        wl_fmt(p, sizeof p, "%s/.mark", root);
        {
            int fd = wl_open(p, WL_O_WRONLY | WL_O_CREAT, 0644);

            if (fd < 0 || wl_pwrite(fd, mark, sizeof mark, 0) != (long)sizeof mark) bad++;
            if (fd >= 0) { wl_fsync(fd); wl_close(fd); }
        }
        for (int i = 0; i < nfd; i++) { bad += wl_fsync(fds[i]) != 0; wl_close(fds[i]); }
        wl_emit("D %u\n", r);
    }
    return bad;
}

#endif /* EXT2_CRASH_WORKLOAD_H */
