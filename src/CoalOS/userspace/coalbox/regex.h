/* Regular expressions for the coalbox applets (regex.c). */
#ifndef COALBOX_REGEX_H
#define COALBOX_REGEX_H

#include <libc/stddef.h>

#define RE_EXT     1        /* extended syntax (grep -E, sed -E) */
#define RE_ICASE   2        /* ignore case */
#define RE_WORD    4        /* grep -w: no word character right before or after the match */
#define RE_LINE    8        /* grep -x: the match is the whole text */
#define RE_LITERAL 16       /* grep -F: every byte stands for itself */
#define RE_NL_ALT  32       /* a newline in the pattern separates alternatives (grep) */
#define RE_SED     64       /* \n and \t stand for newline and tab (sed) */
#define RE_NL_NEG  128      /* . and [^...] do not match a newline */

#define RE_NOTBOL  1        /* exec: the text does not start a line, ^ does not match at its start */

struct cb_re;
struct cb_re *cb_re_compile(const char *pat, size_t patlen, int flags, char *err, size_t errlen);
void cb_re_free(struct cb_re *re);
int cb_re_nsub(const struct cb_re *re);
/* Searches text[start..len). Returns 1 on a match, 0 without one, -1 out of memory. With nm > 0, m[0..2nm) get the
 * start and end of the match and of groups 1..nm-1 ((size_t)-1 for a group that did not take part). With nm == 0
 * it only answers whether there is a match, which is faster. */
int cb_re_exec(const struct cb_re *re, const char *text, size_t len, size_t start, int eflags, size_t *m, int nm);
/* A literal every match contains (lower case under RE_ICASE), NULL if none; *whole: the pattern is just that. */
const char *cb_re_must(const struct cb_re *re, size_t *len, int *whole);

#endif
