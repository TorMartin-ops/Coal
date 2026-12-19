/* Mounts an image in the ext2 harness and looks up one path: its inode, and with it the attribute block, is read.
 * Prints the result and the attributes the driver accepted. usage: ext2xattr IMG PATH [PATH...] */
#include <stdio.h>

struct hstat { unsigned long long ino, nlink, mode, uid, gid, size, blocks, rdev; };
int k_mount(const char *img, const char *opts);
int k_stat(const char *path, int follow, struct hstat *o);
extern unsigned long g_xattr_loads, g_xattr_max_len, g_commands;

int main(int argc, char **argv) {
    struct hstat hs;

    if (argc < 3) { fprintf(stderr, "usage: ext2xattr IMG PATH\n"); return 2; }
    int rc = k_mount(argv[1], NULL);
    if (rc) { printf("mount %d\n", rc); return 1; }
    rc = k_stat(argv[2], 0, &hs);
    printf("stat %d loads %lu max_len %lu\n", rc, g_xattr_loads, g_xattr_max_len);
    for (int i = 3; i < argc; i++) printf("stat %s %d\n", argv[i], k_stat(argv[i], 0, &hs));
    printf("commands %lu\n", g_commands);
    return 0;
}
