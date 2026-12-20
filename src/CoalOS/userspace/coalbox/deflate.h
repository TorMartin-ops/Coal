/* DEFLATE and gzip (deflate.c). */
#ifndef COALBOX_DEFLATE_H
#define COALBOX_DEFLATE_H

#include <libc/stddef.h>
#include <libc/sys/types.h>

typedef ssize_t (*cb_read_fn)(void *ctx, void *buf, size_t n);         /* bytes read, 0 at the end, -1 error */
typedef int (*cb_write_fn)(void *ctx, const void *buf, size_t n);      /* 0, or -1 on error */

unsigned int cb_crc32(unsigned int crc, const unsigned char *p, size_t n);
/* Decompresses gzip data (one or more members). 0 on success; -1 with *err set. */
int cb_gunzip(cb_read_fn rd, void *rdctx, cb_write_fn wr, void *wrctx, const char **err);
/* Compresses into one gzip member; name (or NULL) goes into the header. 0, or -1 with *err set. */
int cb_gzip(cb_read_fn rd, void *rdctx, cb_write_fn wr, void *wrctx, const char *name, const char **err);
/* fd-based callbacks: ctx points to an int fd. */
ssize_t cb_fd_read(void *ctx, void *buf, size_t n);
int cb_fd_write(void *ctx, const void *buf, size_t n);

#endif
