/* gzip, gunzip, zcat (deflate.c does the work).
 *
 *   gzip [-cdfkqtv1-9] [FILE...]      gunzip [-cfkqtv] [FILE...]      zcat [FILE...]
 *
 * gzip FILE writes FILE.gz and removes FILE (unless -k or -c); gunzip FILE.gz writes FILE. Without files, or with
 * "-", stdin goes to stdout. -1..-9 are accepted; the compressor has one level (see deflate.c).
 * Exit status: 0; 1 on an error. */

#include "cb.h"
#include "deflate.h"

static int g_stdout, g_decompress, g_force, g_keep, g_test, g_quiet;

static int one(const char *name) {
    int in = 0, out = 1, to_file = 0;
    char *outname = NULL;
    const char *err = NULL;
    struct stat st;
    if (name && strcmp(name, "-")) {
        in = open(name, O_RDONLY);
        if (in < 0) { cb_flush(); fprintf(stderr, "%s: %s: %s\n", prog, name, strerror(errno)); return 1; }
        if (fstat(in, &st) == 0 && S_ISDIR(st.st_mode)) {
            fprintf(stderr, "%s: %s is a directory -- ignored\n", prog, name);
            close(in);
            return 1;
        }
        if (!g_stdout && !g_test) {
            size_t n = strlen(name);
            if (g_decompress) {
                if (n > 3 && !strcmp(name + n - 3, ".gz")) outname = strdup(name), outname[n - 3] = 0;
                else if (n > 4 && !strcmp(name + n - 4, ".tgz")) { outname = malloc(n + 1); memcpy(outname, name, n - 4); strcpy(outname + n - 4, ".tar"); }
                else { fprintf(stderr, "%s: %s: unknown suffix -- ignored\n", prog, name); close(in); return 1; }
            } else {
                if (n > 3 && !strcmp(name + n - 3, ".gz") && !g_force) {
                    fprintf(stderr, "%s: %s already has .gz suffix -- unchanged\n", prog, name);
                    close(in);
                    return 1;
                }
                outname = malloc(n + 4);
                strcpy(outname, name);
                strcat(outname, ".gz");
            }
            struct stat os;
            if (!g_force && stat(outname, &os) == 0) {
                fprintf(stderr, "%s: %s already exists; not overwritten\n", prog, outname);
                free(outname);
                close(in);
                return 1;
            }
            out = open(outname, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode & 0777);
            if (out < 0) { fprintf(stderr, "%s: %s: %s\n", prog, outname, strerror(errno)); free(outname); close(in); return 1; }
            to_file = 1;
        }
    }
    if (g_test) {
        int null = open("/dev/null", O_WRONLY);
        out = null;
    }
    cb_flush();
    int rc = g_decompress || g_test ? cb_gunzip(cb_fd_read, &in, cb_fd_write, &out, &err)
                                    : cb_gzip(cb_fd_read, &in, cb_fd_write, &out, to_file ? name : NULL, &err);
    if (in > 0) close(in);
    if (to_file || g_test) close(out);
    if (rc) {
        fprintf(stderr, "%s: %s: %s\n", prog, name ? name : "stdin", err ? err : "error");
        if (to_file) unlink(outname);
        free(outname);
        return 1;
    }
    if (to_file && !g_keep) unlink(name);
    free(outname);
    return 0;
}

static int run(int argc, char **argv) {
    static const struct cb_longopt longs[] = {
        { "stdout", 0, 'c' }, { "to-stdout", 0, 'c' }, { "decompress", 0, 'd' }, { "uncompress", 0, 'd' },
        { "force", 0, 'f' }, { "keep", 0, 'k' }, { "test", 0, 't' }, { "quiet", 0, 'q' }, { "verbose", 0, 'v' },
        { "fast", 0, '1' }, { "best", 0, '9' }, { "no-name", 0, 'n' }, { "name", 0, 'N' }, { NULL, 0, 0 },
    };
    int c, rc = 0;
    cb_optind = 0;
    while ((c = cb_getopt(argc, argv, "cdfkqtvnN123456789", longs)) != -1) {
        switch (c) {
        case 'c': g_stdout = 1; break;
        case 'd': g_decompress = 1; break;
        case 'f': g_force = 1; break;
        case 'k': g_keep = 1; break;
        case 't': g_test = 1; break;
        case 'q': g_quiet = 1; break;
        case 'v': case 'n': case 'N': break;
        default:
            if (c >= '1' && c <= '9') break;
            fprintf(stderr, "Try '%s --help' for more information.\n", prog);
            return 1;
        }
    }
    if (cb_optind >= argc) return one(NULL);
    for (int i = cb_optind; i < argc; i++) rc |= one(argv[i]);
    return rc;
}

int gzip_main(int argc, char **argv) { return run(argc, argv); }
int gunzip_main(int argc, char **argv) { g_decompress = 1; return run(argc, argv); }
int zcat_main(int argc, char **argv) { g_decompress = 1; g_stdout = 1; return run(argc, argv); }
