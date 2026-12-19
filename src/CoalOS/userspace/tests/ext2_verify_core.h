/* Checks the mounted file system against it; the includer provides the vf_* primitives.
 * Manifest lines:
 *   F path v...   the file must show one of the listed states: "-" absent, "len:crc" (hex crc of the content), or
 *                 "len:crc@k": that length, and the first k bytes have this crc (the rest is not looked at)
 *                 "g:seed:orig:max:blk": a file that was being written and has not been fsynced: each byte is either
 *                 a byte of the generated content (ext2_crash_gen.h) or zero, and the size is at most max, or exactly
 *                 max rounded up to the block size blk with zeros behind max. The second form is what e2fsck leaves
 *                 when the cut fell between a sync's indirect block and its inode: the block map already lists the
 *                 file's last block (whose data that sync had written first), the inode still has an older size, and
 *                 the repair sets the size to the end of the last mapped block
 *   R name...     at least one of the names must exist (a file that was being renamed)
 * Every directory below ROOT and /lost+found is also walked and every regular file read, which catches damage that no
 * manifest line names. No file may show a block of VF_STALE: the crash suite fills the free blocks of the image with it
 * before the workload runs, so a file that shows it has been given a block that it never wrote (the content of a
 * deleted file on a real disk). Prints "ext2_verify: N paths, B bad" and returns the number of bad ones. */
#ifndef EXT2_VERIFY_CORE_H
#define EXT2_VERIFY_CORE_H

struct vf_stat { unsigned mode; long size; };
static int vf_lstat(const char *path, struct vf_stat *out);       /* provided by the includer, after this header */

#include "ext2_crash_gen.h"

#define VF_IFMT 0170000
#define VF_IFDIR 0040000
#define VF_IFREG 0100000
#define VF_STALE "@@COALSTALE@@!!!"                    /* 16 bytes, repeated through every block that was free */
#define VF_STALE_LEN 16
#define VF_STALE_STEP 1024                              /* the smallest block: a stale block starts on a multiple of it */

static long vf_stale_seen;                              /* blocks of VF_STALE found in files */

/* Length of the file and the crc of its first `limit` bytes (all of them when limit < 0); len is -1 on a read error. */
static unsigned vf_crc_limit(const char *path, long *len, long limit) {
    static unsigned char buf[32768];
    unsigned h = 2166136261u;
    int fd = vf_open(path, 0);
    long off = 0, n, crc_to = limit;

    *len = -1;
    if (fd < 0) return 0;
    while ((n = vf_pread(fd, buf, sizeof buf, off)) > 0) {
        long use = crc_to < 0 || off + n <= crc_to ? n : crc_to - off;

        for (long i = 0; i < use; i++) h = (h ^ buf[i]) * 16777619u;
        for (long i = (VF_STALE_STEP - off % VF_STALE_STEP) % VF_STALE_STEP; i + VF_STALE_LEN <= n; i += VF_STALE_STEP)
            if (!vf_strncmp((const char *)buf + i, VF_STALE, VF_STALE_LEN)) vf_stale_seen++;
        off += n;
    }
    vf_close(fd);
    *len = n < 0 ? -1 : off;
    return h;
}

static unsigned vf_crc_file(const char *path, long *len) { return vf_crc_limit(path, len, -1); }

static int vf_walk(const char *dir, int depth, long *files) {
    static char names[8][4096];
    struct vf_stat st;
    char path[300];
    int bad = 0, fd = vf_open(dir, 0x10000);

    if (fd < 0 || depth > 6) return 0;                  /* a directory that is not there is for the manifest to judge */
    for (;;) {
        int n = vf_getdents(fd, names[depth], sizeof names[depth]);

        if (n < 0) { bad++; break; }
        if (n == 0) break;
        for (int pos = 0; pos < n; ) {
            unsigned short reclen = *(unsigned short *)(names[depth] + pos + 16);
            const char *name = names[depth] + pos + 19;

            pos += reclen;
            if (!vf_strcmp(name, ".") || !vf_strcmp(name, "..")) continue;
            vf_fmt(path, sizeof path, "%s/%s", dir, name);
            if (vf_lstat(path, &st)) { bad++; continue; }
            if ((st.mode & VF_IFMT) == VF_IFDIR) bad += vf_walk(path, depth + 1, files);
            else if ((st.mode & VF_IFMT) == VF_IFREG) {
                long len;
                vf_crc_file(path, &len);
                bad += len != st.size;
                (*files)++;
            }
        }
    }
    vf_close(fd);
    return bad;
}

/* "seed:orig:max:blk": see the manifest format above. */
static int vf_gen_ok(const char *path, const char *spec, const char *end, long size) {
    static unsigned char buf[32768];
    long v[4] = { 0, 0, 0, 0 }, off = 0, n;
    int k = 0, fd;

    for (const char *c = spec; c < end && k < 4; c++) { if (*c == ':') k++; else v[k] = v[k] * 10 + (*c - '0'); }
    if (size > v[2] && (!v[3] || size != (v[2] + v[3] - 1) / v[3] * v[3])) return 0;
    fd = vf_open(path, 0);
    if (fd < 0) return 0;
    while ((n = vf_pread(fd, buf, sizeof buf, off)) > 0) {
        for (long i = 0; i < n; i++) if (buf[i] && buf[i] != wl_gen_byte((unsigned)v[0], v[1], off + i)) { vf_close(fd); return 0; }
        off += n;
    }
    vf_close(fd);
    return n == 0 && off == size;
}

static int vf_state_ok(const char *path, const char *states) {
    struct vf_stat st;
    char want[48];
    long len = -1;
    unsigned crc = 0;
    int exists = vf_lstat(path, &st) == 0, regular = exists && (st.mode & VF_IFMT) == VF_IFREG;

    if (regular) crc = vf_crc_file(path, &len);
    vf_fmt(want, sizeof want, "%ld:%08x", len, crc);
    for (const char *s = states; *s; ) {
        const char *e = s, *at = 0;
        while (*e && *e != ' ') { if (*e == '@') at = e; e++; }
        if (!exists && *s == '-' && e == s + 1) return 1;
        if (regular && s[0] == 'g' && s[1] == ':' && vf_gen_ok(path, s + 2, e, st.size)) return 1;
        if (regular && !at && (int)(e - s) == (int)vf_strlen(want) && !vf_strncmp(s, want, e - s)) return 1;
        if (regular && at) {                                /* len:crc@k */
            long k = 0, plen = -1;
            unsigned pcrc;
            char pre[48];

            for (const char *d = at + 1; d < e; d++) k = k * 10 + (*d - '0');
            pcrc = vf_crc_limit(path, &plen, k);
            vf_fmt(pre, sizeof pre, "%ld:%08x", plen, pcrc);
            if ((int)(at - s) == (int)vf_strlen(pre) - 0 && !vf_strncmp(s, pre, at - s)) return 1;
        }
        s = *e ? e + 1 : e;
    }
    return 0;
}

/* text is the manifest, modified in place. */
static int vf_check(char *text, const char *root) {
    int bad = 0, paths = 0;
    long files = 0;

    for (char *line = text; *line; ) {
        char *eol = line;
        while (*eol && *eol != '\n') eol++;
        char save = *eol;
        *eol = 0;
        if (line[0] == 'F' && line[1] == ' ') {
            char *path = line + 2, *st = path;
            while (*st && *st != ' ') st++;
            if (*st) { *st++ = 0; paths++; if (!vf_state_ok(path, st)) { vf_say("BAD %s\n", path); bad++; } }
        } else if (line[0] == 'R' && line[1] == ' ') {
            struct vf_stat sb;
            int any = 0;

            paths++;
            for (char *w = line + 2; *w; ) {
                char *e = w;
                while (*e && *e != ' ') e++;
                char c = *e;
                *e = 0;
                any |= vf_lstat(w, &sb) == 0;
                *e = c;
                w = c ? e + 1 : e;
            }
            if (!any) { vf_say("BAD all names of %s are gone\n", line + 2); bad++; }
        }
        *eol = save;
        line = save ? eol + 1 : eol;
    }
    vf_stale_seen = 0;
    bad += vf_walk(root, 0, &files);
    bad += vf_walk("/lost+found", 0, &files);
    if (vf_stale_seen) { vf_say("BAD %ld blocks that no file wrote are readable in files (stale data)\n", vf_stale_seen); bad++; }
    vf_say("ext2_verify: %d paths, %ld files read, %d bad\n", paths, files, bad);
    return bad;
}

#endif /* EXT2_VERIFY_CORE_H */
