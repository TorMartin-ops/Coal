/**
 * @file syscall_cred.c
 * @brief capget, capset, the capability operations of prctl, getgroups and setgroups.
 */
#include "syscall_internal.h"
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

#define CAP_VERSION_1 0x19980330u               /* one 32-bit word per set */
#define CAP_VERSION_2 0x20071026u               /* two, as in version 3 */
#define CAP_VERSION_3 0x20080522u

struct cap_header { uint32_t version; int32_t pid; };
struct cap_data { uint32_t effective, permitted, inheritable; };

static bool subset(uint64_t a, uint64_t b) { return !(a & ~b); }

/* The words per set for the version the caller speaks. An unknown one is answered with the newest and EINVAL. */
static long cap_words(uintptr_t uhdr, struct cap_header *h) {
    uint32_t newest = CAP_VERSION_3;

    if (copy_from_user(h, (const void *)uhdr, sizeof(*h)) != 0) return -EFAULT;
    if (h->version == CAP_VERSION_1) return 1;
    if (h->version == CAP_VERSION_2 || h->version == CAP_VERSION_3) return 2;
    return copy_to_user((void *)uhdr, &newest, sizeof(newest)) ? -EFAULT : -EINVAL;
}

long sc_capget(uintptr_t uhdr, uintptr_t udata) {
    struct cap_header h;
    struct cap_data d[2];
    struct cred_caps c;
    long words = cap_words(uhdr, &h);

    if (!udata) return words == -EINVAL || words > 0 ? 0 : words;       /* a question about the version only */
    if (words < 0) return words;
    if (h.pid < 0) return -EINVAL;
    uintptr_t fl = tasklist_lock();
    const pcb_t *p = h.pid ? process_find((uint32_t)h.pid) : get_current_process();
    if (p) c = p->caps;
    tasklist_unlock(fl);
    if (!p) return -ESRCH;
    for (int i = 0; i < 2; i++)
        d[i] = (struct cap_data){ (uint32_t)(c.effective >> 32 * i), (uint32_t)(c.permitted >> 32 * i), (uint32_t)(c.inheritable >> 32 * i) };
    return copy_to_user((void *)udata, d, (size_t)words * sizeof(d[0])) ? -EFAULT : 0;
}

long sc_capset(uintptr_t uhdr, uintptr_t udata) {
    struct cap_header h;
    struct cap_data d[2] = { { 0 } };
    pcb_t *p = get_current_process();
    struct cred_caps *c = &p->caps;
    long words = cap_words(uhdr, &h);

    if (words < 0) return words;
    if (h.pid && h.pid != (int32_t)p->pid) return -EPERM;
    if (copy_from_user(d, (const void *)udata, (size_t)words * sizeof(d[0])) != 0) return -EFAULT;
    uint64_t eff = ((uint64_t)d[1].effective << 32 | d[0].effective) & CAP_ALL, perm = ((uint64_t)d[1].permitted << 32 | d[0].permitted) & CAP_ALL,
             inh = ((uint64_t)d[1].inheritable << 32 | d[0].inheritable) & CAP_ALL;
    if (!cred_capable(p, CAP_SETPCAP) && !subset(inh, c->inheritable | c->permitted)) return -EPERM;
    if (!subset(inh, c->inheritable | c->bounding) || !subset(perm, c->permitted) || !subset(eff, perm)) return -EPERM;
    uintptr_t fl = tasklist_lock();
    c->effective = eff;
    c->permitted = perm;
    c->inheritable = inh;
    c->ambient &= perm & inh;
    tasklist_unlock(fl);
    return 0;
}

#define PR_GET_KEEPCAPS     7
#define PR_SET_KEEPCAPS     8
#define PR_CAPBSET_READ     23
#define PR_CAPBSET_DROP     24
#define PR_GET_SECUREBITS   27
#define PR_CAP_AMBIENT      47
#define PR_CAP_AMBIENT_IS_SET    1
#define PR_CAP_AMBIENT_RAISE     2
#define PR_CAP_AMBIENT_LOWER     3
#define PR_CAP_AMBIENT_CLEAR_ALL 4
#define SECBIT_KEEP_CAPS    0x10

/* prctl operations on the sets; anything else is EINVAL. */
long prctl_caps(int op, uintptr_t a2, uintptr_t a3, uintptr_t a4, uintptr_t a5) {
    pcb_t *p = get_current_process();
    struct cred_caps *c = &p->caps;

    switch (op) {
    case PR_GET_KEEPCAPS: return c->keep;
    case PR_SET_KEEPCAPS:
        if (a2 > 1) return -EINVAL;
        c->keep = a2;
        return 0;
    case PR_GET_SECUREBITS: return c->keep ? SECBIT_KEEP_CAPS : 0;
    case PR_CAPBSET_READ:
        return a2 > CAP_LAST_CAP ? -EINVAL : (long)(c->bounding >> a2 & 1);
    case PR_CAPBSET_DROP:
        if (!cred_capable(p, CAP_SETPCAP)) return -EPERM;
        if (a2 > CAP_LAST_CAP) return -EINVAL;
        c->bounding &= ~CAP_BIT(a2);
        return 0;
    case PR_CAP_AMBIENT:
        if (a2 == PR_CAP_AMBIENT_CLEAR_ALL) {
            if (a3 | a4 | a5) return -EINVAL;
            c->ambient = 0;
            return 0;
        }
        if ((a4 | a5) || a3 > CAP_LAST_CAP) return -EINVAL;
        if (a2 == PR_CAP_AMBIENT_IS_SET) return (long)(c->ambient >> a3 & 1);
        if (a2 == PR_CAP_AMBIENT_LOWER) { c->ambient &= ~CAP_BIT(a3); return 0; }
        if (a2 != PR_CAP_AMBIENT_RAISE) return -EINVAL;
        if (!(c->permitted & c->inheritable & CAP_BIT(a3))) return -EPERM;
        c->ambient |= CAP_BIT(a3);
        return 0;
    default: return -EINVAL;
    }
}

/* ---- supplementary groups ------------------------------------------------------ */

long sc_getgroups(int32_t size, uintptr_t ulist) {
    const struct cred_groups *g = get_current_process()->groups;
    uint32_t n = g ? g->n : 0;

    if (size < 0) return -EINVAL;
    if (!size) return n;
    if (n > (uint32_t)size) return -EINVAL;
    return n && copy_to_user((void *)ulist, g->gid, n * sizeof(uint32_t)) ? -EFAULT : (long)n;
}

static void sift(uint32_t *a, uint32_t i, uint32_t n) {
    for (uint32_t kid; (kid = 2 * i + 1) < n; i = kid) {
        if (kid + 1 < n && a[kid + 1] > a[kid]) kid++;
        if (a[i] >= a[kid]) return;
        uint32_t t = a[i]; a[i] = a[kid]; a[kid] = t;
    }
}

static void heapsort(uint32_t *a, uint32_t n) {
    for (uint32_t i = n / 2; i-- > 0;) sift(a, i, n);
    for (uint32_t end = n; end-- > 1;) {
        uint32_t t = a[0]; a[0] = a[end]; a[end] = t;
        sift(a, 0, end);
    }
}

long sc_setgroups(int32_t size, uintptr_t ulist) {
    pcb_t *p = get_current_process();
    struct cred_groups *g = NULL, *old;

    if (!cred_capable(p, CAP_SETGID)) return -EPERM;
    if ((uint32_t)size > NGROUPS_MAX) return -EINVAL;
    if (size) {
        g = kmalloc(sizeof(*g) + (size_t)size * sizeof(uint32_t));
        if (!g) return -ENOMEM;
        g->refs = 1;
        g->n = (uint32_t)size;
        if (copy_from_user(g->gid, (const void *)ulist, (size_t)size * sizeof(uint32_t)) != 0) { kfree(g); return -EFAULT; }
        for (int32_t i = 0; i < size; i++)
            if (g->gid[i] == 0xFFFFFFFFu) { kfree(g); return -EINVAL; }
        heapsort(g->gid, g->n);
    }
    uintptr_t fl = tasklist_lock();                 /* /proc/<pid>/status of another task reads the list under it */
    old = p->groups;
    p->groups = g;
    tasklist_unlock(fl);
    cred_groups_put(old);
    return 0;
}
