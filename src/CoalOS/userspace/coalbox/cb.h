/* Helpers shared by the coalbox applets. */
#ifndef COALBOX_CB_H
#define COALBOX_CB_H

#include <libc/stdio.h>
#include <libc/stdlib.h>
#include <libc/string.h>
#include <libc/unistd.h>
#include <libc/fcntl.h>
#include <libc/errno.h>
#include <libc/ctype.h>
#include <libc/sys/stat.h>
#include <libc/stdarg.h>

extern const char *prog;                /* name of the running applet */

/* Prints "prog: what 'path': strerror(errno)" (or "prog: path: ..." when
 * what is NULL) to stderr and returns 1. */
int cb_err(const char *what, const char *path);
int cb_usage(const char *args);         /* "prog: usage: prog args", returns 1 */
int cb_write_all(int fd, const void *buf, size_t n);
char *cb_join(const char *dir, const char *name);
const char *cb_base(const char *path);
/* Reads a whole (small) file into buf, NUL terminated; returns length or -1. */
long cb_slurp(const char *path, char *buf, size_t cap);
/* Names in a directory except . and ..; NULL on error. Free with cb_free_names. */
char **cb_list_dir(const char *path, int *count);
void cb_free_names(char **names, int count);

int pattern_match(const char *pat, const char *s);    /* shell wildcards, match.c */

/* opt.c: GNU-style options (operands may come first, --long[=value], abbreviations). has_arg: 0 none, 1 required,
 * 2 optional (only as --name=value). Returns the option's val, '?' after printing an error, -1 at the end; then
 * argv[cb_optind..argc) are the operands. */
struct cb_longopt { const char *name; int has_arg; int val; };
extern char *cb_optarg;
extern int cb_optind, cb_optopt;
int cb_optpos_get(void);                /* nonzero: inside a cluster of short options */
#define cb_optpos cb_optpos_get()
int cb_getopt(int argc, char **argv, const char *shorts, const struct cb_longopt *longs);

/* io.c: buffered output (flushed at exit), byte search, a line reader that does not copy. */
void cb_out(const void *p, size_t n);
void cb_outs(const char *s);
void cb_outc(int c);
void cb_outnum(unsigned long long v);
void cb_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void cb_flush(void);
int cb_out_failed(void);                /* flushes; nonzero if a write to stdout failed */
void *cb_memchr(const void *s, int c, size_t n);
void *cb_memrchr(const void *s, int c, size_t n);
size_t cb_count_byte(const void *s, int c, size_t n);
struct cb_fixed { const char *s; size_t n, rare; int fold; };
void cb_fixed_init(struct cb_fixed *f, const char *needle, size_t n, int fold);
const char *cb_fixed_find(const struct cb_fixed *f, const char *hay, size_t n);
struct cb_lr { int fd, eof, err, sep; char *buf; size_t cap, len, pos, scanned; };
int cb_lr_open(struct cb_lr *r, const char *path);     /* NULL or "-": stdin */
ssize_t cb_lr_fill(struct cb_lr *r);
char *cb_lr_next(struct cb_lr *r, size_t *len, int *nl);
void cb_lr_close(struct cb_lr *r);
char *cb_read_all(const char *path, size_t *len);
int cb_is_applet(const char *name);              /* coalbox.c */
int cb_run(char **argv, int stdin_null);          /* fork, execvp, wait: exit status (127 not found) */
int cb_run_in(char **argv, const char *dir);      /* the same, run in directory dir */

#define DECL(n) int n##_main(int argc, char **argv);
#include "applets.h"
APPLET_LIST(DECL)
#undef DECL

#endif
