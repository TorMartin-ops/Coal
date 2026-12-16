/**
 * @file syscall_user.c
 * @brief Moving paths and argument vectors across the user boundary.
 */

#include "syscall_internal.h"
#include <kernel/memory/kmalloc.h>
#include <kernel/memory/paging.h>
#include <kernel/lib/string.h>

#define PATH_CHUNK 128          /* paths are short: do not copy the rest of the page for each one */

int copy_path_from_user(const char *user, char *kbuf, size_t size) {
    size_t len = 0;

    while (len < size) {
        /* Never read past the page holding the next byte: the string may end just before an unmapped page. */
        size_t chunk = PAGE_SIZE - (((uintptr_t)user + len) & (PAGE_SIZE - 1));
        if (chunk > PATH_CHUNK) chunk = PATH_CHUNK;
        if (chunk > size - len) chunk = size - len;

        if (copy_from_user(kbuf + len, user + len, chunk) != 0)
            return -EFAULT;
        const char *nul = memchr(kbuf + len, 0, chunk);
        if (nul)
            return nul == kbuf ? -ENOENT : 0;
        len += chunk;
    }
    return -ENAMETOOLONG;
}

#define ARG_CHUNK_MIN 128        /* most arguments are short: the first read of one does not fetch the rest of its page */
#define VEC_BATCH     32        /* pointers read from the vector at a time */

/* One user string onto the end of the list. Beyond its own limit, or the room left in the list's: -E2BIG. */
static long copy_arg(exec_args_t *a, uintptr_t ustr) {
    size_t max = EXEC_ARG_LIMIT - exec_args_charge(a) - sizeof(uintptr_t), len = 0, step = ARG_CHUNK_MIN;

    if (max > EXEC_ARG_STRLEN) max = EXEC_ARG_STRLEN;
    while (len < max) {
        /* Never read past the page holding the next byte: the string may end just before an unmapped page. */
        size_t room, chunk = PAGE_SIZE - ((ustr + len) & (PAGE_SIZE - 1));
        char *dst = exec_args_room(a, &room);

        if (!dst) return -ENOMEM;
        if (chunk > step) chunk = step;
        if (chunk > room) chunk = room;
        if (chunk > max - len) chunk = max - len;
        if (copy_from_user(dst, (const void *)(ustr + len), chunk) != 0) return -EFAULT;
        const char *nul = memchr(dst, 0, chunk);
        if (nul) {
            exec_args_advance(a, (size_t)(nul - dst) + 1);
            return 0;
        }
        exec_args_advance(a, chunk);
        len += chunk;
        if (step < PAGE_SIZE) step *= 2;
    }
    return -E2BIG;
}

/* The strings of a NULL-terminated user pointer array onto the end of the list; *count is how many. A list is bounded by
 * what it is charged (strings and pointers), never by a fixed number of entries. */
static long copy_strv(uintptr_t user_vec, exec_args_t *a, size_t *count) {
    uintptr_t batch[VEC_BATCH];

    if (!user_vec) return 0;
    for (;;) {
        /* Whole pointers up to the end of the page, as the terminator may be the last word before an unmapped page.
         * A pointer that straddles two pages is read alone. */
        size_t n = (PAGE_SIZE - (user_vec & (PAGE_SIZE - 1))) / sizeof(uintptr_t);

        if (n > VEC_BATCH) n = VEC_BATCH;
        if (n == 0) n = 1;
        if (copy_from_user(batch, (const void *)user_vec, n * sizeof(uintptr_t)) != 0) return -EFAULT;
        for (size_t i = 0; i < n; i++) {
            if (!batch[i]) return 0;
            if (exec_args_charge(a) + sizeof(uintptr_t) >= EXEC_ARG_LIMIT) return -E2BIG;      /* no room for a pointer and a NUL */
            long err = copy_arg(a, batch[i]);
            if (err) return err;
            (*count)++;
        }
        user_vec += n * sizeof(uintptr_t);
    }
}

long exec_args_copy(uintptr_t user_argv, uintptr_t user_envp, exec_args_t *out) {
    long err;

    exec_args_init(out);
    err = copy_strv(user_argv, out, &out->argc);
    if (!err) err = copy_strv(user_envp, out, &out->envc);
    if (err) exec_args_free(out);
    return err;
}
