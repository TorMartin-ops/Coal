/* Differential fuzzer: the same seeded operations run on the ext2 driver and on a host directory. */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

struct hstat { unsigned long long ino, nlink, mode, uid, gid, size, blocks, rdev; };
int k_mount(const char *img, const char *opts);
void k_sync(void);
void k_shutdown(void);
int k_open(const char *path, int flags, unsigned mode);
int k_close(int h);
long k_pread(int h, void *b, unsigned long n, long off);
long k_pwrite(int h, const void *b, unsigned long n, long off);
int k_ftruncate(int h, long len);
int k_fsync(int h);
int k_stat(const char *path, int follow, struct hstat *o);
int k_mkdir(const char *p, unsigned m);
int k_unlink(const char *p);
int k_rmdir(const char *p);
int k_rename(const char *a, const char *b);
int k_link(const char *a, const char *b);
int k_symlink(const char *t, const char *p);
int k_readlink(const char *p, char *b, unsigned long n);

static unsigned long long rng = 88172645463325252ull;
static unsigned rnd(unsigned n) { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return (unsigned)(rng % n); }

#define NN 6
static const char *names[NN] = { "a", "b", "c", "d", "e", "f" };
static char host_root[256];

static void pick(char *rel, int depth) {
    rel[0] = 0;
    int d = 1 + (int)rnd(depth);
    for (int i = 0; i < d; i++) { strcat(rel, "/"); strcat(rel, names[rnd(NN)]); }
}
static void hp(char *out, const char *rel) { snprintf(out, 600, "%s%s", host_root, rel); }
static void kp(char *out, const char *rel) { snprintf(out, 600, "/work%s", rel); }

static int fails;
#define CHECK(cond, ...) do { if (!(cond)) { fails++; fprintf(stderr, "MISMATCH op %d: ", opno); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); if (fails > 20) exit(1); } } while (0)


static unsigned char cb1[1 << 20], cb2[1 << 20];
static int cmp_tree(const char *rel, int depth) {
    char H[700], K[700];
    int bad = 0;
    hp(H, rel); kp(K, rel);
    struct stat st; struct hstat hs;
    int x = lstat(H, &st) ? -errno : 0, y = k_stat(K, 0, &hs);
    if (x != y) { fprintf(stderr, "tree %s: host %d ext2 %d\n", rel, x, y); return 1; }
    if (x) return 0;
    if ((st.st_mode & 07777) != (hs.mode & 07777) || (st.st_mode & S_IFMT) != (hs.mode & S_IFMT) || st.st_nlink != hs.nlink) {
        fprintf(stderr, "tree %s: mode %o/%llo nlink %lu/%llu\n", rel, st.st_mode, hs.mode, (unsigned long)st.st_nlink, hs.nlink); bad++;
    }
    if (S_ISREG(st.st_mode)) {
        if ((unsigned long long)st.st_size != hs.size) { fprintf(stderr, "tree %s: size %lld/%llu\n", rel, (long long)st.st_size, hs.size); return bad + 1; }
        int fa = open(H, O_RDONLY), fb = k_open(K, 0, 0);
        for (long off = 0; fa >= 0 && fb >= 0 && off < st.st_size; off += sizeof cb1) {
            long ra = pread(fa, cb1, sizeof cb1, off), rbv = k_pread(fb, cb2, sizeof cb2, off);
            if (ra != rbv || memcmp(cb1, cb2, ra > 0 ? ra : 0)) { fprintf(stderr, "tree %s: data differs near %ld\n", rel, off); bad++; break; }
        }
        if (fa >= 0) close(fa);
        if (fb >= 0) k_close(fb);
    } else if (S_ISLNK(st.st_mode)) {
        char a[300], b[300];
        ssize_t la = readlink(H, a, sizeof a); long lb = k_readlink(K, b, sizeof b);
        if (la != lb || memcmp(a, b, la > 0 ? la : 0)) { fprintf(stderr, "tree %s: link target differs\n", rel); bad++; }
    } else if (S_ISDIR(st.st_mode) && depth < 3) {
        for (int i = 0; i < NN; i++) { char r[200]; snprintf(r, sizeof r, "%s/%s", rel, names[i]); bad += cmp_tree(r, depth + 1); }
    }
    return bad;
}

static void fillbuf(unsigned char *b, unsigned n) { for (unsigned i = 0; i < n; i++) b[i] = (unsigned char)rnd(256); }

int main(int argc, char **argv) {
    if (argc < 5) { fprintf(stderr, "usage: ext2fuzz IMG HOSTDIR SEED NOPS [remount_every]\n"); return 2; }
    const char *img = argv[1];
    snprintf(host_root, sizeof host_root, "%s", argv[2]);
    rng ^= strtoull(argv[3], 0, 0) * 0x9e3779b97f4a7c15ull; rnd(2);
    int nops = atoi(argv[4]);
    int rc = k_mount(img, NULL);
    if (rc) { fprintf(stderr, "mount failed: %d\n", rc); return 1; }
    if (nops) { mkdir(host_root, 0755); k_mkdir("/work", 0755); }
    umask(022);
    static unsigned char wb[1 << 17], rb1[1 << 17], rb2[1 << 17];
    for (int opno = 0; opno < nops; opno++) {
        char rel[128], rel2[128], h1[700], h2[700], k1[700], k2[700];
        pick(rel, 3); pick(rel2, 3);
        hp(h1, rel); hp(h2, rel2); kp(k1, rel); kp(k2, rel2);
        int op = (int)rnd(14);
        int a = 0, b = 0;
        const char *what = "";
        switch (op) {
        case 0: what = "mkdir"; a = mkdir(h1, 0755) ? -errno : 0; b = k_mkdir(k1, 0755); break;
        case 1: what = "unlink"; a = unlink(h1) ? -errno : 0; b = k_unlink(k1); break;
        case 2: what = "rmdir"; a = rmdir(h1) ? -errno : 0; b = k_rmdir(k1); break;
        case 3: {
            what = "rename";
            a = rename(h1, h2) ? -errno : 0; b = k_rename(k1, k2);
            break;
        }
        case 4: what = "link"; a = link(h1, h2) ? -errno : 0; b = k_link(k1, k2); break;
        case 5: {
            what = "symlink";
            char t[64]; unsigned l = rnd(3) == 0 ? 60 + rnd(80) : 1 + rnd(40);
            if (l > 63) l = 63;
            for (unsigned i = 0; i < l; i++) t[i] = 'a' + (char)rnd(26);
            t[l] = 0;
            a = symlink(t, h1) ? -errno : 0; b = k_symlink(t, k1);
            break;
        }
        case 6: case 7: case 8: case 9: {
            what = "write";
            int fa = open(h1, O_RDWR | O_CREAT, 0644);
            int fb = k_open(k1, 2 | 0100, 0644);   /* O_RDWR|O_CREAT */
            a = fa < 0 ? -errno : 0; b = fb < 0 ? fb : 0;
            if (fa >= 0 && fb >= 0) {
                long off = rnd(40) == 0 ? (long)rnd(1u << 31) + (long)rnd(1u << 31) + (long)rnd(1u << 31) : rnd(12) == 0 ? (long)rnd(1u << 30) : rnd(4) == 0 ? (long)rnd(1 << 22) : (long)rnd(70000);
                unsigned n = rnd(5) == 0 ? rnd(1 << 17) : rnd(9000);
                fillbuf(wb, n);
                long ra = pwrite(fa, wb, n, off); if (ra < 0) ra = -errno; long rbv = k_pwrite(fb, wb, n, off);
                CHECK(ra == rbv, "%s pwrite %s off %ld n %u: host %ld ext2 %ld", what, rel, off, n, ra, rbv);
                if (rnd(5) == 0) { long len = rnd(1 << 20); int x = ftruncate(fa, len) ? -errno : 0, y = k_ftruncate(fb, len); CHECK(x == y, "ftruncate %s: %d vs %d", rel, x, y); }
                if (rnd(8) == 0) k_fsync(fb);
            }
            if (fa >= 0) close(fa);
            if (fb >= 0) k_close(fb);
            break;
        }
        case 10: {
            what = "truncate";
            long len = rnd(3) == 0 ? 0 : (long)rnd(1 << 20);
            int fa = open(h1, O_RDWR); int fb = k_open(k1, 2, 0);
            a = fa < 0 ? -errno : 0; b = fb < 0 ? fb : 0;
            if (fa >= 0 && fb >= 0) { int x = ftruncate(fa, len) ? -errno : 0, y = k_ftruncate(fb, len); CHECK(x == y, "truncate %s %ld: %d vs %d", rel, len, x, y); }
            if (fa >= 0) close(fa);
            if (fb >= 0) k_close(fb);
            break;
        }
        case 11: {
            what = "readlink";
            char x[256], y[256];
            ssize_t ra = readlink(h1, x, sizeof x); long rbv = k_readlink(k1, y, sizeof y);
            a = ra < 0 ? -errno : 0; b = rbv < 0 ? (int)rbv : 0;
            if (ra >= 0 && rbv >= 0) CHECK(ra == rbv && !memcmp(x, y, ra), "readlink %s differs", rel);
            break;
        }
        case 12: what = "mkdir"; a = mkdir(h1, 0700) ? -errno : 0; b = k_mkdir(k1, 0700); break;
        case 13: {
            what = "read";
            int fa = open(h1, O_RDONLY); int fb = k_open(k1, 0, 0);
            a = fa < 0 ? -errno : 0; b = fb < 0 ? fb : 0;
            if (fa >= 0 && fb >= 0) {
                long off = rnd(70000); unsigned n = rnd(1 << 17);
                long ra = pread(fa, rb1, n, off); if (ra < 0) ra = -errno; long rbv = k_pread(fb, rb2, n, off);
                CHECK(ra == rbv, "pread %s off %ld n %u: host %ld ext2 %ld", rel, off, n, ra, rbv);
                if (ra == rbv && ra > 0) CHECK(!memcmp(rb1, rb2, ra), "pread %s off %ld data differs", rel, off);
            }
            if (fa >= 0) close(fa);
            if (fb >= 0) k_close(fb);
            break;
        }
        }
        if (a != b) CHECK(0, "%s %s %s: host %d ext2 %d", what, rel, op == 3 || op == 4 ? rel2 : "", a, b);
        if (opno % 50 == 49) {
            /* compare metadata of every name */
            for (int i = 0; i < NN; i++) {
                char r[16]; snprintf(r, sizeof r, "/%s", names[i]);
                char H[700], K[700]; hp(H, r); kp(K, r);
                struct stat st; struct hstat hs;
                int x = lstat(H, &st) ? -errno : 0, y = k_stat(K, 0, &hs);
                if (x != y) { fails++; fprintf(stderr, "stat %s: host %d ext2 %d\n", r, x, y); continue; }
                if (!x) {
                    int dirs = S_ISDIR(st.st_mode);
                    if ((st.st_mode & 07777) != (hs.mode & 07777) || (st.st_mode & S_IFMT) != (hs.mode & S_IFMT) || (!dirs && (unsigned long long)st.st_size != hs.size) || st.st_nlink != hs.nlink) {
                        fails++; fprintf(stderr, "attr %s: host mode %o size %lld nlink %lu ext2 mode %llo size %llu nlink %llu\n", r, st.st_mode, (long long)st.st_size, (unsigned long)st.st_nlink, hs.mode, hs.size, hs.nlink);
                    }
                }
            }
        }
    }
    fails += cmp_tree("", 0);
    k_sync();
    k_shutdown();
    fprintf(stderr, "done: %d ops, %d mismatches\n", nops, fails);
    return fails ? 1 : 0;
}
