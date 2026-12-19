/* Host probe for writes that run out of space: what a refused write leaves in the file.
 *   ext2enospc grow IMG   fill the volume with whole-page writes; grow the file over the place of the refused write
 *                         and read it: the page that write had prepared must read as zeros
 *   ext2enospc hole IMG   a file that is one hole; leave one block free; write two blocks into the hole (the first is
 *                         mapped, the second refused); unlink the filler and sync
 *   ext2enospc read IMG   mount again and read /hole
 * Each prints "nonzero N": the bytes that are not zero where nothing was ever written. */
#include <stdio.h>
#include <string.h>

int k_mount(const char *img, const char *opts);
void k_sync(void);
void k_shutdown(void);
int k_open(const char *path, int flags, unsigned mode);
int k_close(int h);
long k_pread(int h, void *b, unsigned long n, long off);
long k_pwrite(int h, const void *b, unsigned long n, long off);
int k_ftruncate(int h, long len);
int k_unlink(const char *p);
struct hstat { unsigned long long ino, nlink, mode, uid, gid, size, blocks, rdev; };
int k_stat(const char *path, int follow, struct hstat *o);

#define O_RDWR_CREAT 0102

static long nonzero(int h, long off, long len) {
    static unsigned char buf[8192];
    long n = k_pread(h, buf, (unsigned long)len, off), nz = 0;

    if (n != len) return -1;
    for (long i = 0; i < n; i++) nz += buf[i] != 0;
    return nz;
}

/* Writes `piece` bytes at a time until the volume refuses; returns the bytes accepted. */
static long fill(int h, long piece) {
    static char buf[4096];
    long off = 0;

    memset(buf, 'F', sizeof buf);
    while (k_pwrite(h, buf, (unsigned long)piece, off) == piece) off += piece;
    return off;
}

int main(int argc, char **argv) {
    if (argc != 3 || k_mount(argv[2], NULL)) { fprintf(stderr, "usage: ext2enospc grow|hole|read IMG\n"); return 2; }
    if (!strcmp(argv[1], "grow")) {
        int f = k_open("/fill", O_RDWR_CREAT, 0644);
        long off = fill(f, 4096);

        k_ftruncate(f, off + 4096);
        printf("filled %ld\nnonzero %ld\n", off, nonzero(f, off, 4096));
        k_close(f);
    } else if (!strcmp(argv[1], "hole")) {
        static char two[2048];
        struct hstat st;
        int h = k_open("/hole", O_RDWR_CREAT, 0644), f = k_open("/fill", O_RDWR_CREAT, 0644);
        long off, r;

        k_ftruncate(h, 8192);
        off = fill(f, 1024);
        k_sync();
        k_ftruncate(f, off - 1024);                 /* one block is free again ... */
        k_sync();                                   /* ... once the bitmap that frees it is on the disk */
        memset(two, 'A', sizeof two);
        r = k_pwrite(h, two, sizeof two, 0);
        k_stat("/hole", 0, &st);
        printf("filled %ld\nwrite %ld blocks512 %llu\n", off, r, st.blocks);
        k_close(h);
        k_close(f);
        k_unlink("/fill");
        k_sync();
    } else {
        int h = k_open("/hole", 0, 0);

        printf("nonzero %ld\n", h < 0 ? -1L : nonzero(h, 0, 8192));
        if (h >= 0) k_close(h);
    }
    k_shutdown();
    return 0;
}
