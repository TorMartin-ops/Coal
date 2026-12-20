/* ls: GNU ls's output for what agents run.
 *
 *   ls [-1aAdFhlnprRStU] [--all] [--almost-all] [--reverse] [--recursive] [--color[=WHEN]] [FILE...]
 *
 * -l prints GNU's long format: a "total" line per directory (1 KiB blocks, or -h units), columns as wide as the
 * widest entry of that listing, owner and group names from /etc/passwd and /etc/group (numbers with -n or when a
 * name is unknown), "name -> target" for links, and the date as "Mon dd HH:MM", or "Mon dd  YYYY" when the file is
 * more than six months old or in the future. Sorting: by name in byte order; -t newest first and -S largest first,
 * both with ties by name; -r reverses; -U leaves directory order. Exit status 2 when a file cannot be listed. */

#include "cb.h"
#include <libc/time.h>
#include <libc/limits.h>

static int o_long, o_all, o_almost, o_one, o_rec, o_self, o_human, o_time, o_size, o_rev, o_unsorted, o_classify,
           o_slash, o_numeric;

struct ent {
    char *name;                 /* as shown */
    char *path;                 /* for lstat and readlink */
    struct stat st;
    int ok;
};

/* --- user and group names --- */

struct idname { unsigned id; char name[33]; };
static struct idname *users, *groups;
static int nusers = -1, ngroups = -1;

static void load_ids(const char *file, struct idname **v, int *n) {
    *n = 0;
    char buf[8192];
    if (cb_slurp(file, buf, sizeof buf) < 0) return;
    for (char *line = buf, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) *next++ = 0;
        char *f[4] = { line, NULL, NULL, NULL };
        for (int k = 1; k < 4 && f[k - 1]; k++) {
            char *c = strchr(f[k - 1], ':');
            if (c) *c = 0, f[k] = c + 1;
        }
        if (!f[2] || strlen(f[0]) > 32) continue;
        struct idname *nv = realloc(*v, (size_t)(*n + 1) * sizeof **v);
        if (!nv) return;
        *v = nv;
        nv[*n].id = (unsigned)strtoul(f[2], NULL, 10);
        strcpy(nv[*n].name, f[0]);
        (*n)++;
    }
}

static const char *id_name(unsigned id, int group, char *num) {
    if (!o_numeric) {
        if (group && ngroups < 0) load_ids("/etc/group", &groups, &ngroups);
        if (!group && nusers < 0) load_ids("/etc/passwd", &users, &nusers);
        struct idname *v = group ? groups : users;
        int n = group ? ngroups : nusers;
        for (int i = 0; i < n; i++)
            if (v[i].id == id) return v[i].name;
    }
    snprintf(num, 12, "%u", id);
    return num;
}

/* --- formatting --- */

static void human(char *out, size_t cap, unsigned long long b) {
    int unit = 0;
    while ((b >> (10 * unit)) >= 1024 && unit < 6) unit++;
    if (!unit) { snprintf(out, cap, "%llu", b); return; }
    unsigned long long one = 1ull << (10 * unit), tenths = (b * 10 + one - 1) / one;     /* GNU -h rounds up */
    if (tenths < 100) snprintf(out, cap, "%llu.%llu%c", tenths / 10, tenths % 10, "KMGTPE"[unit - 1]);
    else snprintf(out, cap, "%llu%c", (b + one - 1) / one, "KMGTPE"[unit - 1]);
}

static char suffix(const struct stat *st) {
    unsigned m = st->st_mode;
    if (S_ISDIR(m)) return '/';
    if (!o_classify) return 0;
    if (S_ISLNK(m)) return '@';
    if (S_ISFIFO(m)) return '|';
    if (S_ISSOCK(m)) return '=';
    if (S_ISREG(m) && (m & 0111)) return '*';
    return 0;
}

static void show_name(const struct ent *e) {
    cb_outs(e->name);
    if ((o_classify || o_slash) && e->ok) {
        char c = suffix(&e->st);
        if (c && !(o_long && S_ISLNK(e->st.st_mode))) cb_outc(c);
    }
}

struct widths { int links, user, group, size; };

static void cells(const struct ent *e, char *links, char *user, char *group, char *size) {
    char num[12];
    snprintf(links, 24, "%lu", (unsigned long)e->st.st_nlink);
    snprintf(user, 34, "%s", id_name(e->st.st_uid, 0, num));
    snprintf(group, 34, "%s", id_name(e->st.st_gid, 1, num));
    if (S_ISCHR(e->st.st_mode) || S_ISBLK(e->st.st_mode))
        snprintf(size, 24, "%u, %u", (unsigned)((e->st.st_rdev >> 8) & 0xfff), (unsigned)((e->st.st_rdev & 0xff) | ((e->st.st_rdev >> 12) & 0xfff00)));
    else if (o_human) human(size, 24, (unsigned long long)e->st.st_size);
    else snprintf(size, 24, "%llu", (unsigned long long)e->st.st_size);
}

static void long_line(const struct ent *e, const struct widths *w) {
    char mode[11] = "----------";
    unsigned m = e->st.st_mode;
    mode[0] = S_ISDIR(m) ? 'd' : S_ISCHR(m) ? 'c' : S_ISBLK(m) ? 'b' : S_ISLNK(m) ? 'l' : S_ISFIFO(m) ? 'p' : S_ISSOCK(m) ? 's' : '-';
    for (int i = 0; i < 9; i++)
        if (m & (0400u >> i)) mode[1 + i] = "rwx"[i % 3];
    if (m & 04000) mode[3] = mode[3] == 'x' ? 's' : 'S';
    if (m & 02000) mode[6] = mode[6] == 'x' ? 's' : 'S';
    if (m & 01000) mode[9] = mode[9] == 'x' ? 't' : 'T';
    time_t t = e->st.st_mtime, now = time(NULL);
    struct tm tm;
    char when[24], links[24], user[34], group[34], size[24];
    gmtime_r(&t, &tm);
    strftime(when, sizeof when, (t > now || now - t > 15778476L) ? "%b %e  %Y" : "%b %e %H:%M", &tm);  /* 6 months */
    cells(e, links, user, group, size);
    cb_printf("%s %*s %-*s %-*s %*s %s ", mode, w->links, links, w->user, user, w->group, group, w->size, size, when);
    show_name(e);
    if (S_ISLNK(m)) {
        char target[PATH_MAX];
        ssize_t n = readlink(e->path, target, sizeof target - 1);
        if (n >= 0) {
            target[n] = 0;
            cb_outs(" -> ");
            cb_outs(target);
        }
    }
    cb_outc('\n');
}

static int cmp_ent(const void *a, const void *b) {
    const struct ent *x = a, *y = b;
    int r = 0;
    if (o_time) {
        if (x->st.st_mtime != y->st.st_mtime) r = x->st.st_mtime > y->st.st_mtime ? -1 : 1;
        else if (x->st.st_mtime_nsec != y->st.st_mtime_nsec) r = x->st.st_mtime_nsec > y->st.st_mtime_nsec ? -1 : 1;
    } else if (o_size) {
        if (x->st.st_size != y->st.st_size) r = x->st.st_size > y->st.st_size ? -1 : 1;
    }
    if (!r) r = strcmp(x->name, y->name);
    return o_rev ? -r : r;
}

/* Prints a set of entries: long lines, one per line, or columns on a terminal. */
static void print_entries(struct ent *v, int n, int total_line) {
    if (o_long) {
        struct widths w = { 0, 0, 0, 0 };
        unsigned long long blocks = 0;
        for (int i = 0; i < n; i++) {
            if (!v[i].ok) continue;
            char links[24], user[34], group[34], size[24];
            cells(&v[i], links, user, group, size);
            int l;
            if ((l = (int)strlen(links)) > w.links) w.links = l;
            if ((l = (int)strlen(user)) > w.user) w.user = l;
            if ((l = (int)strlen(group)) > w.group) w.group = l;
            if ((l = (int)strlen(size)) > w.size) w.size = l;
            blocks += (unsigned long long)v[i].st.st_blocks;
        }
        if (total_line) {
            char t[24];
            if (o_human) human(t, sizeof t, blocks * 512);
            else snprintf(t, sizeof t, "%llu", (blocks + 1) / 2);
            cb_printf("total %s\n", t);
        }
        for (int i = 0; i < n; i++)
            if (v[i].ok) long_line(&v[i], &w);
        return;
    }
    int cols = 1, wid = 0;
    if (!o_one && isatty(1)) {
        for (int i = 0; i < n; i++) if ((int)strlen(v[i].name) + 1 > wid) wid = (int)strlen(v[i].name) + 1;
        cols = 80 / (wid + 2);
        if (cols < 1) cols = 1;
    }
    int rows = (n + cols - 1) / cols;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols && r + c * rows < n; c++) {
            struct ent *e = &v[r + c * rows];
            show_name(e);
            if (r + (c + 1) * rows < n) {
                int len = (int)strlen(e->name) + ((o_classify || o_slash) && e->ok && suffix(&e->st) ? 1 : 0);
                for (; len < wid + 2; len++) cb_outc(' ');
            }
        }
        cb_outc('\n');
    }
}

static void free_entries(struct ent *v, int n) {
    for (int i = 0; i < n; i++) free(v[i].name), free(v[i].path);
    free(v);
}

static int ls_dir(const char *path) {
    int n, rc = 0;
    char **names = cb_list_dir(path, &n);
    if (!names) {
        cb_flush();
        fprintf(stderr, "ls: cannot open directory '%s': %s\n", path, strerror(errno));
        return 2;
    }
    struct ent *v = calloc((size_t)n + 2, sizeof *v);
    if (!v) { fputs("ls: out of memory\n", stderr); exit(2); }
    int k = 0;
    if (o_all) {
        v[k++].name = strdup(".");
        v[k++].name = strdup("..");
    }
    for (int i = 0; i < n; i++) {
        if (names[i][0] == '.' && !o_all && !o_almost) continue;
        v[k++].name = strdup(names[i]);
    }
    cb_free_names(names, n);
    int need_stat = o_long || o_time || o_size || o_classify || o_slash || o_rec;
    for (int i = 0; i < k; i++) {
        v[i].path = cb_join(path, v[i].name);
        if (need_stat) {
            v[i].ok = lstat(v[i].path, &v[i].st) == 0;
            if (!v[i].ok) {
                cb_flush();
                fprintf(stderr, "ls: cannot access '%s': %s\n", v[i].path, strerror(errno));
                rc = 1;
            }
        }
    }
    if (!o_unsorted) qsort(v, (size_t)k, sizeof *v, cmp_ent);
    print_entries(v, k, 1);
    for (int i = 0; o_rec && i < k; i++) {
        if (!v[i].ok || !S_ISDIR(v[i].st.st_mode) || !strcmp(v[i].name, ".") || !strcmp(v[i].name, "..")) continue;
        cb_printf("\n%s:\n", v[i].path);
        int r = ls_dir(v[i].path);
        if (r > rc) rc = r;
    }
    free_entries(v, k);
    return rc;
}

static const struct cb_longopt longs[] = {
    { "all", 0, 'a' }, { "almost-all", 0, 'A' }, { "reverse", 0, 'r' }, { "recursive", 0, 'R' },
    { "directory", 0, 'd' }, { "human-readable", 0, 'h' }, { "classify", 0, 'F' }, { "numeric-uid-gid", 0, 'n' },
    { "color", 2, 'c' }, { "colour", 2, 'c' }, { NULL, 0, 0 },
};

int ls_main(int argc, char **argv) {
    int c, rc = 0;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "1aAdFhlnprRStUC", longs)) != -1) {
        switch (c) {
        case 'l': o_long = 1; break;
        case 'n': o_long = o_numeric = 1; break;
        case 'a': o_all = 1; break;
        case 'A': o_almost = 1; break;
        case '1': o_one = 1; break;
        case 'C': o_one = 0; break;
        case 'R': o_rec = 1; break;
        case 'd': o_self = 1; break;
        case 'h': o_human = 1; break;
        case 't': o_time = 1; o_size = 0; break;
        case 'S': o_size = 1; o_time = 0; break;
        case 'r': o_rev = 1; break;
        case 'U': o_unsorted = 1; break;
        case 'F': o_classify = 1; break;
        case 'p': o_slash = 1; break;
        case 'c': break;
        default:
            fputs("Try 'ls --help' for more information.\n", stderr);
            return 2;
        }
    }
    if (o_all) o_almost = 0;
    char *here[] = { "." };
    int nargs = argc - cb_optind;
    char **args = nargs ? argv + cb_optind : here;
    if (!nargs) nargs = 1;

    /* files (and, with -d, directories) first, as one listing; then each directory */
    struct ent *files = calloc((size_t)nargs, sizeof *files), *dirs = calloc((size_t)nargs, sizeof *dirs);
    int nf = 0, nd = 0;
    if (!files || !dirs) { fputs("ls: out of memory\n", stderr); return 2; }
    for (int i = 0; i < nargs; i++) {
        struct stat st;
        /* a link named on the command line is followed, unless it is listed long (as GNU ls) */
        int r = o_long || o_self || o_classify ? lstat(args[i], &st) : stat(args[i], &st);
        if (r < 0 && !(o_long || o_self) && lstat(args[i], &st) == 0) r = 0;
        if (r < 0) {
            cb_flush();
            fprintf(stderr, "ls: cannot access '%s': %s\n", args[i], strerror(errno));
            rc = 2;
            continue;
        }
        if (S_ISLNK(st.st_mode) && !o_self && !o_long) {
            struct stat t;
            if (stat(args[i], &t) == 0) st = t;
        }
        struct ent *e = S_ISDIR(st.st_mode) && !o_self ? &dirs[nd++] : &files[nf++];
        e->name = strdup(args[i]);
        e->path = strdup(args[i]);
        e->st = st;
        e->ok = 1;
    }
    if (!o_unsorted) {
        qsort(files, (size_t)nf, sizeof *files, cmp_ent);
        qsort(dirs, (size_t)nd, sizeof *dirs, cmp_ent);
    }
    if (nf) print_entries(files, nf, 0);
    for (int i = 0; i < nd; i++) {
        if (nf || i || nargs > 1 || o_rec) cb_printf("%s%s:\n", nf || i ? "\n" : "", dirs[i].name);
        int r = ls_dir(dirs[i].path);
        if (r > rc) rc = r;
    }
    free_entries(files, nf);
    free_entries(dirs, nd);
    if (cb_out_failed()) return 2;
    return rc;
}
