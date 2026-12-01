/**
 * @file uaccess.c
 * @brief Validation of user ranges and copying to/from user space.
 */

#include <kernel/memory/uaccess.h>
#include <kernel/memory/mm.h>
#include <kernel/process/process.h>
#include <kernel/debug/lockdep.h>

static mm_struct_t *current_mm(void) {
    pcb_t *p = get_current_process();
    return p ? p->mm : NULL;
}

static bool user_range(int type, uintptr_t addr, size_t n, bool populate) {
    mm_struct_t *mm = current_mm();
    return mm && addr && mm_access_ok(mm, addr, n, type == VERIFY_WRITE, populate);
}

bool access_ok(int type, const_userptr_t uaddr, size_t size) {
    return size == 0 || user_range(type, (uintptr_t)uaddr, size, false);
}

/* The copy runs after the pages were made present (and private, for a write), but the kernel is preemptible: a thread of the same
 * process that runs in between (on this CPU, or another with the lock handed over) can fork (copy-on-write downgrade) or unmap them. A
 * kernel-mode fault does not resolve anything, it ends the copy short: populate the rest again and go on a few times. */
#define COPY_RETRIES 8

size_t copy_from_user(kernelptr_t k_dst, const_userptr_t u_src, size_t n) {
    if (n == 0)
        return 0;
    might_sleep();                      /* the copy can fault */
    for (int i = 0; n && i < COPY_RETRIES; i++) {
        size_t left;

        if (!user_range(VERIFY_READ, (uintptr_t)u_src, n, true))
            return n;
        left = _raw_copy_from_user(k_dst, u_src, n);
        k_dst = (uint8_t *)k_dst + (n - left);
        u_src = (const uint8_t *)u_src + (n - left);
        n = left;
    }
    return n;
}

size_t copy_to_user(userptr_t u_dst, const_kernelptr_t k_src, size_t n) {
    if (n == 0)
        return 0;
    might_sleep();
    for (int i = 0; n && i < COPY_RETRIES; i++) {
        size_t left;

        if (!user_range(VERIFY_WRITE, (uintptr_t)u_dst, n, true))
            return n;
        left = _raw_copy_to_user(u_dst, k_src, n);
        u_dst = (uint8_t *)u_dst + (n - left);
        k_src = (const uint8_t *)k_src + (n - left);
        n = left;
    }
    return n;
}
