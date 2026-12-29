/* tar: create, list and extract archives, as GNU tar does for the options agents use.
 *
 *   tar -c|-x|-t [-zvkmpO] [-f ARCHIVE] [-C DIR] [--strip-components=N] [--exclude=GLOB]... [MEMBER...]
 *   (also the old form without a dash: tar xzf ARCHIVE)
 *
 * Writes POSIX ustar headers, with GNU long-name records ('L', 'K') for names over 100 bytes; reads ustar, old GNU,
 * GNU long names and pax extended headers (path, linkpath, size, mtime). Regular files, directories, symbolic and
 * hard links; other member types are skipped with a warning. -z compresses or decompresses through a child process
 * (deflate.c), as GNU tar runs gzip. Members with a ".." component are skipped and leading "/" is removed, as GNU
 * tar does by default. -f - (or no -f) is stdin/stdout. -j and -J (bzip2, xz) are refused.
 * Exit status: 0; 2 on a fatal error, a member not found or a member that could not be extracted. */

#include "cb.h"
#include "deflate.h"
#include <libc/time.h>
#include <libc/limits.h>
#include <libc/sys/wait.h>
#include <libc/syscall.h>

static int t_create, t_extract, t_list, t_gzip, t_verbose, t_keep, t_nomtime, t_stdout, t_strip;
static const char *t_file, *t_dir;
static char **t_excludes;
static int t_nexcludes, rc;
static int arch_fd = -1;
static unsigned long long arch_pos;                    /* bytes read from the archive stream */
static pid_t zpid;

#define RECORD 10240                                   /* tar's unit of reading and padding: 20 blocks */

static void warn(const char *fmt, const char *a, const char *b) {
    cb_flush();
    fprintf(stderr, "tar: ");
    fprintf(stderr, fmt, a, b);
    fputc('\n', stderr);
}

static void fatal(const char *fmt, const char *a, const char *b) {
    warn(fmt, a, b);
    fputs("tar: Error is not recoverable: exiting now\n", stderr);
    exit(2);
}

static int excluded(const char *name) {
    for (int i = 0; i < t_nexcludes; i++) {
        if (pattern_match(t_excludes[i], name)) return 1;
        for (const char *p = name; (p = strchr(p, '/')); ) {       /* GNU: a pattern may match any trailing part */
            p++;
            if (pattern_match(t_excludes[i], p)) return 1;
        }
    }
    return 0;
}

/* --- the archive stream (through gzip when -z) --- */

static void open_archive(int writing) {
    int fd;
    if (!t_file || !strcmp(t_file, "-")) fd = writing ? 1 : 0;
    else {
        fd = writing ? open(t_file, O_WRONLY | O_CREAT | O_TRUNC, 0666) : open(t_file, O_RDONLY);
        if (fd < 0) fatal(writing ? "%s: Cannot open: %s" : "%s: Cannot open: %s", t_file, strerror(errno));
    }
    if (!t_gzip) { arch_fd = fd; return; }
    int p[2];
    if (pipe(p) < 0) fatal("%s%s", "cannot create pipe: ", strerror(errno));
    cb_flush();
    fflush(stdout);
    zpid = fork();
    if (zpid < 0) fatal("%s%s", "cannot fork: ", strerror(errno));
    if (zpid == 0) {
        const char *err = NULL;
        int r;
        if (writing) {
            close(p[1]);
            r = cb_gzip(cb_fd_read, &p[0], cb_fd_write, &fd, NULL, &err);
        } else {
            close(p[0]);
            r = cb_gunzip(cb_fd_read, &fd, cb_fd_write, &p[1], &err);
        }
        if (r) {
            fprintf(stderr, "tar: %s: %s\n", writing ? "gzip" : "gzip -d", err ? err : "error");
            _exit(2);
        }
        _exit(0);
    }
    if (writing) { close(p[0]); arch_fd = p[1]; }
    else { close(p[1]); arch_fd = p[0]; }
    if (fd > 1) close(fd);
}

/* Reads what follows the end of the archive. Archives are padded with zeros (to 10 KiB records, or more), and the last
 * of them may still be on their way: closing the pipe now would kill the writer with SIGPIPE, which looks like a failed
 * decompression. From the own child everything is read, so that it also checks the gzip trailer; from another program's
 * pipe the rest of the record, as GNU tar does, because more data may follow there. */
static void drain_archive(void) {
    char buf[4096];
    size_t left = (RECORD - arch_pos % RECORD) % RECORD;
    while (zpid || left) {
        ssize_t r = read(arch_fd, buf, zpid || left > sizeof buf ? sizeof buf : left);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) break;
        if (!zpid) left -= (size_t)r;
    }
}

static void close_archive(void) {
    if (!t_create) drain_archive();
    if (arch_fd > 1 || zpid) close(arch_fd);
    if (zpid) {
        int st;
        while (waitpid(zpid, &st, 0) < 0 && errno == EINTR) {}
        if (!WIFEXITED(st) || WEXITSTATUS(st)) {
            if (WIFSIGNALED(st)) fprintf(stderr, "tar: Child died with signal %d\n", WTERMSIG(st));
            else if (!t_create) fprintf(stderr, "tar: Child returned status %d\n", WEXITSTATUS(st));
            rc = 2;
        }
    }
}

static int read_full(void *buf, size_t n) {           /* 1 complete, 0 clean end, -1 truncated */
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(arch_fd, (char *)buf + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return got ? -1 : 0;
        got += (size_t)r;
        arch_pos += (unsigned long long)r;
    }
    return 1;
}

static void write_full(const void *buf, size_t n) {
    if (cb_write_all(arch_fd, buf, n) < 0) fatal("%s: Cannot write: %s", t_file ? t_file : "-", strerror(errno));
}

/* --- headers --- */

struct hdr {
    char name[100], mode[8], uid[8], gid[8], size[12], mtime[12], chksum[8], type, linkname[100];
    char magic[6], version[2], uname[32], gname[32], devmajor[8], devminor[8], prefix[155], pad[12];
};

static void octal(char *f, size_t w, unsigned long long v) {
    snprintf(f, w, "%0*llo", (int)w - 1, v);
}

static unsigned long long from_octal(const char *f, size_t w) {
    unsigned long long v = 0;
    size_t i = 0;
    if ((unsigned char)f[0] & 0x80) {                   /* GNU base-256 for big values */
        v = (unsigned char)f[0] & 0x7f;
        for (i = 1; i < w; i++) v = v << 8 | (unsigned char)f[i];
        return v;
    }
    while (i < w && (f[i] == ' ' || f[i] == 0)) i++;
    for (; i < w && f[i] >= '0' && f[i] <= '7'; i++) v = v * 8 + (unsigned)(f[i] - '0');
    return v;
}

static void checksum(struct hdr *h) {
    memset(h->chksum, ' ', 8);
    unsigned sum = 0;
    for (size_t i = 0; i < 512; i++) sum += ((unsigned char *)h)[i];
    snprintf(h->chksum, 8, "%06o", sum);
    h->chksum[7] = ' ';
}

static const char *id_name(unsigned id, const char *file, char *buf) {
    char text[8192];
    if (cb_slurp(file, text, sizeof text) >= 0) {
        for (char *line = text, *next; line && *line; line = next) {
            next = strchr(line, '\n');
            if (next) *next++ = 0;
            char *c1 = strchr(line, ':'), *c2 = c1 ? strchr(c1 + 1, ':') : NULL;
            if (c2 && (unsigned)strtoul(c2 + 1, NULL, 10) == id && c1 - line < 32) {
                memcpy(buf, line, (size_t)(c1 - line));
                buf[c1 - line] = 0;
                return buf;
            }
        }
    }
    buf[0] = 0;
    return buf;
}

static void long_record(char type, const char *s) {
    struct hdr h;
    memset(&h, 0, sizeof h);
    strcpy(h.name, "././@LongLink");
    octal(h.mode, 8, 0644);
    octal(h.uid, 8, 0);
    octal(h.gid, 8, 0);
    size_t n = strlen(s) + 1;
    octal(h.size, 12, n);
    octal(h.mtime, 12, 0);
    h.type = type;
    memcpy(h.magic, "ustar ", 6);
    memcpy(h.version, " ", 2);
    strcpy(h.uname, "root");
    strcpy(h.gname, "root");
    checksum(&h);
    write_full(&h, 512);
    char block[512];
    for (size_t off = 0; off < n; off += 512) {
        memset(block, 0, sizeof block);
        memcpy(block, s + off, n - off < 512 ? n - off : 512);
        write_full(block, 512);
    }
}

/* --- create --- */

struct hlink { unsigned long dev, ino; char *name; };
static struct hlink *links;
static int nlinks;

static void add_path(const char *path, const char *name);

static void add_entry(const char *path, const char *name, const struct stat *st) {
    char aname[PATH_MAX + 2];
    snprintf(aname, sizeof aname, "%s%s", name, S_ISDIR(st->st_mode) && name[strlen(name) - 1] != '/' ? "/" : "");
    struct hdr h;
    memset(&h, 0, sizeof h);
    char target[PATH_MAX] = "";
    char type = '0';
    unsigned long long size = 0;
    if (S_ISDIR(st->st_mode)) type = '5';
    else if (S_ISLNK(st->st_mode)) {
        ssize_t n = readlink(path, target, sizeof target - 1);
        if (n < 0) { warn("%s: Cannot readlink: %s", path, strerror(errno)); rc = 2; return; }
        target[n] = 0;
        type = '2';
    } else if (S_ISREG(st->st_mode)) {
        if (st->st_nlink > 1) {
            for (int i = 0; i < nlinks; i++)
                if (links[i].dev == st->st_dev && links[i].ino == st->st_ino) {
                    type = '1';
                    snprintf(target, sizeof target, "%s", links[i].name);
                    break;
                }
            if (type == '0') {
                links = realloc(links, (size_t)(nlinks + 1) * sizeof *links);
                links[nlinks].dev = st->st_dev, links[nlinks].ino = st->st_ino, links[nlinks].name = strdup(aname);
                nlinks++;
            }
        }
        if (type == '0') size = (unsigned long long)st->st_size;
    } else {
        warn("%s: %s", path, "socket ignored or special file not archived");
        return;
    }
    int fd = -1;
    if (type == '0') {
        fd = open(path, O_RDONLY);
        if (fd < 0) { warn("%s: Cannot open: %s", path, strerror(errno)); rc = 2; return; }
    }
    if (strlen(aname) > 100) long_record('L', aname);
    if (strlen(target) > 100) long_record('K', target);
    memcpy(h.name, aname, strlen(aname) < 100 ? strlen(aname) : 100);
    memcpy(h.linkname, target, strlen(target) < 100 ? strlen(target) : 100);
    octal(h.mode, 8, st->st_mode & 07777);
    octal(h.uid, 8, st->st_uid);
    octal(h.gid, 8, st->st_gid);
    octal(h.size, 12, size);
    octal(h.mtime, 12, (unsigned long long)st->st_mtime);
    h.type = type;
    memcpy(h.magic, "ustar", 6);
    memcpy(h.version, "00", 2);
    char nb[33];
    id_name(st->st_uid, "/etc/passwd", nb);
    memcpy(h.uname, nb, strlen(nb));
    id_name(st->st_gid, "/etc/group", nb);
    memcpy(h.gname, nb, strlen(nb));
    checksum(&h);
    write_full(&h, 512);
    if (t_verbose) { cb_outs(aname); cb_outc('\n'); cb_flush(); }
    if (fd >= 0) {
        static char buf[65536];
        unsigned long long left = size;
        while (left) {
            ssize_t r = read(fd, buf, sizeof buf < left ? sizeof buf : (size_t)left);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) {                               /* shrank while reading: pad with zeros, as GNU */
                warn("%s: File shrank by %s bytes; padding with zeros", path, "some");
                memset(buf, 0, sizeof buf);
                while (left) {
                    size_t k = left < sizeof buf ? (size_t)left : sizeof buf;
                    write_full(buf, k);
                    left -= k;
                }
                rc = 1;
                break;
            }
            write_full(buf, (size_t)r);
            left -= (unsigned long long)r;
        }
        size_t pad = (size_t)((512 - size % 512) % 512);
        if (pad) { memset(buf, 0, pad); write_full(buf, pad); }
        close(fd);
    }
    if (type == '5') {
        int n;
        char **v = cb_list_dir(path, &n);
        if (!v) { warn("%s: Cannot open: %s", path, strerror(errno)); rc = 2; return; }
        for (int i = 0; i < n; i++) {
            char *cp = cb_join(path, v[i]), *cn = cb_join(name, v[i]);
            add_path(cp, cn);
            free(cp);
            free(cn);
        }
        cb_free_names(v, n);
    }
}

static void add_path(const char *path, const char *name) {
    if (excluded(name)) return;
    struct stat st;
    if (lstat(path, &st) < 0) { warn("%s: Cannot stat: %s", path, strerror(errno)); rc = 2; return; }
    add_entry(path, name, &st);
}

static int do_create(int n, char **members) {
    if (!n) fatal("%s%s", "Cowardly refusing to create an empty archive", "");
    open_archive(1);
    for (int i = 0; i < n; i++) {
        const char *name = members[i];
        char *clean = strdup(name);
        char *c = clean;
        if (*c == '/') {
            static int told;
            if (!told++) warn("%s%s", "Removing leading `/' from member names", "");
            while (*c == '/') c++;
        }
        size_t l = strlen(c);
        while (l > 1 && c[l - 1] == '/') c[--l] = 0;
        add_path(name, *c ? c : ".");
        free(clean);
    }
    static char zero[1024];
    write_full(zero, sizeof zero);                     /* two zero blocks end the archive */
    /* GNU pads to a 10 KiB record */
    close_archive();
    return rc;
}

/* --- list and extract --- */

static int link_cb(const char *from, const char *to) { return link(from, to); }

static int members_n;
static char **members_v;
static char *found;

static int wanted(const char *name) {
    if (!members_n) return 1;
    for (int i = 0; i < members_n; i++) {
        size_t l = strlen(members_v[i]);
        while (l > 1 && members_v[i][l - 1] == '/') l--;
        if (!strncmp(name, members_v[i], l) && (name[l] == 0 || name[l] == '/')) { found[i] = 1; return 1; }
        if (pattern_match(members_v[i], name)) { found[i] = 1; return 1; }
    }
    return 0;
}

static void mkdirs(char *path) {                       /* the directories leading to path */
    for (char *p = path + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        mkdir(path, 0777);
        *p = '/';
    }
}

struct dirtime { char *name; long mtime; unsigned mode; };
static struct dirtime *dirtimes;
static int ndirtimes;

static void set_mtime(const char *path, long t) {
    long times[2] = { t, t };
    __syscall_ret(__SC3(SYS_UTIME, path, times, 0));
}

static void list_line(const struct hdr *h, const char *name, const char *link, unsigned long long size) {
    if (!t_verbose) { cb_outs(name); cb_outc('\n'); return; }
    char mode[11] = "----------";
    unsigned m = (unsigned)from_octal(h->mode, 8);
    char t = h->type;
    mode[0] = t == '5' ? 'd' : t == '2' ? 'l' : t == '1' ? 'h' : t == '3' ? 'c' : t == '4' ? 'b' : t == '6' ? 'p' : '-';
    if (t == '1') mode[0] = 'h';
    for (int i = 0; i < 9; i++) if (m & (0400u >> i)) mode[1 + i] = "rwx"[i % 3];
    if (mode[0] == 'h') mode[0] = 'h';
    char ug[80], sz[24], when[32];
    char un[33], gn[33];
    memcpy(un, h->uname, 32); un[32] = 0;
    memcpy(gn, h->gname, 32); gn[32] = 0;
    if (!un[0]) snprintf(un, sizeof un, "%llu", from_octal(h->uid, 8));
    if (!gn[0]) snprintf(gn, sizeof gn, "%llu", from_octal(h->gid, 8));
    snprintf(ug, sizeof ug, "%s/%s", un, gn);
    snprintf(sz, sizeof sz, "%llu", size);
    time_t mt = (time_t)from_octal(h->mtime, 12);
    struct tm tm;
    gmtime_r(&mt, &tm);
    strftime(when, sizeof when, "%Y-%m-%d %H:%M", &tm);
    int w = 18 - (int)strlen(ug);
    if (w < (int)strlen(sz)) w = (int)strlen(sz);
    cb_printf("%s %s %*s %s %s", mode[0] == 'h' ? (mode[0] = '-', mode) : mode, ug, w, sz, when, name);
    if (t == '2') { cb_outs(" -> "); cb_outs(link); }
    if (t == '1') { cb_outs(" link to "); cb_outs(link); }
    cb_outc('\n');
}

static int skip_data(unsigned long long size) {
    char buf[512];
    for (unsigned long long b = (size + 511) / 512; b; b--)
        if (read_full(buf, 512) != 1) return -1;
    return 0;
}

static const char *strip(const char *name) {
    const char *p = name;
    for (int i = 0; i < t_strip; i++) {
        const char *s = strchr(p, '/');
        if (!s) return NULL;
        p = s + 1;
        while (*p == '/') p++;
    }
    return *p ? p : NULL;
}

static int unsafe(const char *name) {
    for (const char *p = name; *p;) {
        if (p[0] == '.' && p[1] == '.' && (p[2] == '/' || !p[2])) return 1;
        const char *s = strchr(p, '/');
        if (!s) break;
        p = s + 1;
    }
    return 0;
}

static int do_read(int n, char **members) {
    members_n = n;
    members_v = members;
    found = calloc((size_t)n + 1, 1);
    open_archive(0);
    char *longname = NULL, *longlink = NULL, *paxpath = NULL, *paxlink = NULL;
    long long paxsize = -1;
    long paxmtime = -1;
    int zeros = 0, any = 0;
    struct hdr h;
    for (;;) {
        int r = read_full(&h, 512);
        if (r == 0) { if (!any) { warn("%s%s", "This does not look like a tar archive", ""); rc = 2; } break; }
        if (r < 0) { warn("%s%s", "Unexpected EOF in archive", ""); rc = 2; break; }
        int allzero = 1;
        for (int i = 0; i < 512; i++) if (((unsigned char *)&h)[i]) { allzero = 0; break; }
        if (allzero) { if (++zeros == 2) break; continue; }
        zeros = 0;
        unsigned sum = 0;
        for (int i = 0; i < 512; i++) sum += (i >= 148 && i < 156) ? ' ' : ((unsigned char *)&h)[i];
        if (sum != (unsigned)from_octal(h.chksum, 8)) {
            if (!any) { warn("%s%s", "This does not look like a tar archive", ""); fputs("tar: Exiting with failure status due to previous errors\n", stderr); exit(2); }
            warn("%s%s", "Skipping to next header", "");
            rc = 2;
            continue;
        }
        any = 1;
        unsigned long long size = from_octal(h.size, 12);
        if (h.type == 'L' || h.type == 'K' || h.type == 'x' || h.type == 'g') {
            char *data = malloc((size_t)size + 1);
            if (!data) fatal("%s%s", "out of memory", "");
            char blk[512];
            for (unsigned long long off = 0; off < size; off += 512) {
                if (read_full(blk, 512) != 1) fatal("%s%s", "Unexpected EOF in archive", "");
                memcpy(data + off, blk, size - off < 512 ? (size_t)(size - off) : 512);
            }
            data[size] = 0;
            if (h.type == 'L') { free(longname); longname = data; }
            else if (h.type == 'K') { free(longlink); longlink = data; }
            else {
                if (h.type == 'x') {                    /* pax: "LEN key=value\n" records */
                    for (char *p = data; p < data + size;) {
                        char *sp = strchr(p, ' ');
                        long len = strtol(p, NULL, 10);
                        if (!sp || len <= 0 || p + len > data + size) break;
                        char *kv = sp + 1, *eq = strchr(kv, '='), *end = p + len - 1;
                        if (eq && eq < end) {
                            *end = 0;
                            *eq = 0;
                            if (!strcmp(kv, "path")) { free(paxpath); paxpath = strdup(eq + 1); }
                            else if (!strcmp(kv, "linkpath")) { free(paxlink); paxlink = strdup(eq + 1); }
                            else if (!strcmp(kv, "size")) paxsize = strtoll(eq + 1, NULL, 10);
                            else if (!strcmp(kv, "mtime")) paxmtime = strtol(eq + 1, NULL, 10);
                        }
                        p += len;
                    }
                }
                free(data);
            }
            continue;
        }
        char name[PATH_MAX + 260], link[PATH_MAX];
        if (paxpath) snprintf(name, sizeof name, "%s", paxpath);
        else if (longname) snprintf(name, sizeof name, "%s", longname);
        else if (!memcmp(h.magic, "ustar", 5) && h.prefix[0] && memcmp(h.magic, "ustar ", 6))
            snprintf(name, sizeof name, "%.155s/%.100s", h.prefix, h.name);
        else snprintf(name, sizeof name, "%.100s", h.name);
        if (paxlink) snprintf(link, sizeof link, "%s", paxlink);
        else if (longlink) snprintf(link, sizeof link, "%s", longlink);
        else snprintf(link, sizeof link, "%.100s", h.linkname);
        if (paxsize >= 0) size = (unsigned long long)paxsize;
        long mtime = paxmtime >= 0 ? paxmtime : (long)from_octal(h.mtime, 12);
        free(longname); free(longlink); free(paxpath); free(paxlink);
        longname = longlink = paxpath = paxlink = NULL;
        paxsize = -1;
        paxmtime = -1;
        int has_data = h.type == '0' || h.type == 0 || h.type == '7';
        if (!wanted(name)) { if (has_data && skip_data(size)) break; continue; }
        if (t_list) {
            list_line(&h, name, link, has_data ? size : 0);
            if (has_data && skip_data(size)) { warn("%s%s", "Unexpected EOF in archive", ""); rc = 2; break; }
            continue;
        }
        /* extract */
        const char *dst = name;
        while (*dst == '/') {
            static int told;
            if (!told++) warn("%s%s", "Removing leading `/' from member names", "");
            dst++;
        }
        const char *stripped = strip(dst);
        if (!stripped || unsafe(stripped)) {
            if (stripped) { warn("%s: %s", name, "Member name contains '..'"); rc = 2; }
            if (has_data && skip_data(size)) break;
            continue;
        }
        if (t_verbose && !t_stdout) { cb_outs(name); cb_outc('\n'); cb_flush(); }
        char path[PATH_MAX + 260];
        snprintf(path, sizeof path, "%s", stripped);
        size_t pl = strlen(path);
        while (pl > 1 && path[pl - 1] == '/') path[--pl] = 0;
        unsigned mode = (unsigned)from_octal(h.mode, 8) & 07777;
        if (t_stdout) {
            if (has_data) {
                char blk[512];
                for (unsigned long long off = 0; off < size; off += 512) {
                    if (read_full(blk, 512) != 1) { warn("%s%s", "Unexpected EOF in archive", ""); rc = 2; goto out; }
                    cb_out(blk, size - off < 512 ? (size_t)(size - off) : 512);
                }
            }
            continue;
        }
        mkdirs(path);
        struct stat st;
        if (h.type == '5') {
            if (mkdir(path, 0700 | mode) < 0 && errno != EEXIST) { warn("%s: Cannot mkdir: %s", path, strerror(errno)); rc = 2; }
            dirtimes = realloc(dirtimes, (size_t)(ndirtimes + 1) * sizeof *dirtimes);
            dirtimes[ndirtimes].name = strdup(path), dirtimes[ndirtimes].mtime = mtime, dirtimes[ndirtimes].mode = mode;
            ndirtimes++;
            continue;
        }
        if (t_keep && lstat(path, &st) == 0) {
            warn("%s: Cannot open: %s", path, "File exists");
            rc = 2;
            if (has_data && skip_data(size)) break;
            continue;
        }
        if (lstat(path, &st) == 0 && !S_ISDIR(st.st_mode)) unlink(path);
        if (h.type == '2') {
            if (symlink(link, path) < 0) { warn("%s: Cannot create symlink to '%s'", path, link); rc = 2; }
            continue;
        }
        if (h.type == '1') {
            const char *ls = strip(link);
            if (!ls || link_cb(ls, path) < 0) { warn("%s: Cannot hard link to '%s'", path, link); rc = 2; }
            continue;
        }
        if (!has_data) {
            warn("%s: %s", name, "Unsupported member type; skipped");
            if (skip_data(size)) break;
            continue;
        }
        int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, mode ? mode : 0644);
        if (fd < 0) {
            warn("%s: Cannot open: %s", path, strerror(errno));
            rc = 2;
            if (skip_data(size)) break;
            continue;
        }
        static char buf[65536];
        unsigned long long left = (size + 511) / 512 * 512, data_left = size;
        while (left) {
            size_t k = left < sizeof buf ? (size_t)left : sizeof buf;
            if (read_full(buf, k) != 1) { warn("%s%s", "Unexpected EOF in archive", ""); rc = 2; close(fd); goto out; }
            size_t w = data_left < k ? (size_t)data_left : k;
            if (w && cb_write_all(fd, buf, w) < 0) { warn("%s: Cannot write: %s", path, strerror(errno)); rc = 2; }
            data_left -= w;
            left -= k;
        }
        close(fd);
        if (mode) chmod(path, mode);
        if (!t_nomtime) set_mtime(path, mtime);
    }
out:
    close_archive();
    for (int i = ndirtimes; i-- > 0;) {                /* directories last: extracting into them changed their times */
        if (dirtimes[i].mode) chmod(dirtimes[i].name, dirtimes[i].mode);
        if (!t_nomtime) set_mtime(dirtimes[i].name, dirtimes[i].mtime);
    }
    for (int i = 0; i < n; i++)
        if (!found[i]) { warn("%s: %s", members[i], "Not found in archive"); rc = 2; }
    if (rc == 2 && (t_list || t_extract)) { cb_flush(); fputs("tar: Exiting with failure status due to previous errors\n", stderr); }
    return rc;
}


static const struct cb_longopt longs[] = {
    { "create", 0, 'c' }, { "extract", 0, 'x' }, { "get", 0, 'x' }, { "list", 0, 't' }, { "file", 1, 'f' },
    { "gzip", 0, 'z' }, { "gunzip", 0, 'z' }, { "verbose", 0, 'v' }, { "directory", 1, 'C' },
    { "to-stdout", 0, 'O' }, { "keep-old-files", 0, 'k' }, { "touch", 0, 'm' }, { "preserve-permissions", 0, 'p' },
    { "same-permissions", 0, 'p' }, { "strip-components", 1, 'S' }, { "exclude", 1, 'E' }, { "no-same-owner", 0, 'o' },
    { "same-owner", 0, 'o' }, { "bzip2", 0, 'j' }, { "xz", 0, 'J' }, { "wildcards", 0, 'W' }, { "overwrite", 0, 'W' },
    { "numeric-owner", 0, 'W' }, { NULL, 0, 0 },
};

int tar_main(int argc, char **argv) {
    /* the old form: the first argument is a bundle of letters, their arguments follow in order */
    if (argc > 1 && argv[1][0] != '-') {
        const char *b = argv[1];
        char **nv = malloc((size_t)(argc + (int)strlen(b) + 1) * sizeof *nv);
        int k = 0, next = 2;
        nv[k++] = argv[0];
        for (const char *p = b; *p; p++) {
            char *o = malloc(3);
            o[0] = '-', o[1] = *p, o[2] = 0;
            nv[k++] = o;
            if (strchr("fCT", *p) && next < argc) nv[k++] = argv[next++];
        }
        for (; next < argc; next++) nv[k++] = argv[next];
        nv[k] = NULL;
        argv = nv;
        argc = k;
    }
    int c;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "cxtf:zvC:OkmpojJ", longs)) != -1) {
        switch (c) {
        case 'c': t_create = 1; break;
        case 'x': t_extract = 1; break;
        case 't': t_list = 1; break;
        case 'f': t_file = cb_optarg; break;
        case 'z': t_gzip = 1; break;
        case 'v': t_verbose = 1; break;
        case 'C': t_dir = cb_optarg; break;
        case 'O': t_stdout = 1; break;
        case 'k': t_keep = 1; break;
        case 'm': t_nomtime = 1; break;
        case 'p': case 'o': case 'W': break;
        case 'S': t_strip = atoi(cb_optarg); break;
        case 'E':
            t_excludes = realloc(t_excludes, (size_t)(t_nexcludes + 1) * sizeof *t_excludes);
            t_excludes[t_nexcludes++] = cb_optarg;
            break;
        case 'j': case 'J':
            fputs("tar: bzip2 and xz are not supported here; use -z\n", stderr);
            return 2;
        default:
            fputs("Try 'tar --help' for more information.\n", stderr);
            return 2;
        }
    }
    if (t_create + t_extract + t_list != 1) {
        fputs(t_create + t_extract + t_list ? "tar: You may not specify more than one '-Acdtrux', '--delete' or  '--test-label' option\n"
                                            : "tar: You must specify one of the '-Acdtrux', '--delete' or '--test-label' options\n", stderr);
        fputs("Try 'tar --help' or 'tar --usage' for more information.\n", stderr);
        return 2;
    }
    /* the archive is opened before -C takes effect (GNU opens it relative to the starting directory) */
    if (t_file && strcmp(t_file, "-") && t_file[0] != '/' && t_dir) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof cwd)) {
            char *abs = cb_join(cwd, t_file);
            t_file = abs;
        }
    }
    if (t_dir && chdir(t_dir) < 0) fatal("%s: Cannot open: %s", t_dir, strerror(errno));
    int r = t_create ? do_create(argc - cb_optind, argv + cb_optind) : do_read(argc - cb_optind, argv + cb_optind);
    if (cb_out_failed()) return 2;
    return r;
}
