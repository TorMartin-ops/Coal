/**
 * @file cred.c
 * @brief Capability sets and supplementary groups of a task (see cred.h), with the rules of capabilities(7).
 *
 * Credentials belong to one thread and only that thread changes them. Others look at them under the tasklist lock (/proc,
 * capget of another thread), so a change that frees something is made under it.
 */
#include <kernel/process/cred.h>
#include <kernel/process/process.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

bool cred_capable(const pcb_t *p, int cap) { return p->caps.effective & CAP_BIT(cap); }

bool capable(int cap) {
    const pcb_t *p = get_current_process();
    return !p || cred_capable(p, cap);
}

bool cred_has_group(const pcb_t *p, uint32_t gid) {
    const struct cred_groups *g = p->groups;
    uint32_t lo = 0, hi = g ? g->n : 0;

    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (g->gid[mid] == gid) return true;
        if (g->gid[mid] < gid) lo = mid + 1; else hi = mid;
    }
    return false;
}

bool cred_in_group(uint32_t gid) {
    const pcb_t *p = get_current_process();
    return p && (p->gid[1] == gid || cred_has_group(p, gid));
}

void cred_init(pcb_t *p) {
    p->caps = (struct cred_caps){ .permitted = CAP_INITIAL, .effective = CAP_INITIAL, .bounding = CAP_INITIAL };
}

void cred_fork(pcb_t *child, const pcb_t *parent) {
    memcpy(child->uid, parent->uid, sizeof(child->uid));
    memcpy(child->gid, parent->gid, sizeof(child->gid));
    child->caps = parent->caps;
    child->groups = parent->groups;
    if (child->groups) __atomic_fetch_add(&child->groups->refs, 1, __ATOMIC_ACQ_REL);
}

void cred_groups_put(struct cred_groups *g) {
    if (g && __atomic_sub_fetch(&g->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(g);
}

void cred_exec(pcb_t *p) {
    struct cred_caps *c = &p->caps;
    bool root = p->uid[1] == 0;

    p->uid[2] = p->uid[1];
    p->gid[2] = p->gid[1];
    uint64_t gain = root || p->uid[0] == 0 ? c->bounding | c->inheritable : 0;
    if (p->no_new_privs) gain &= c->permitted;                  /* what was given up stays given up */
    c->permitted = gain | c->ambient;
    c->effective = root ? c->permitted : c->ambient;
    c->keep = false;
}

void cred_uids_changed(pcb_t *p, const uint32_t old[3]) {
    struct cred_caps *c = &p->caps;

    if ((!old[0] || !old[1] || !old[2]) && p->uid[0] && p->uid[1] && p->uid[2]) {
        if (!c->keep) c->permitted = c->effective = 0;
        c->ambient = 0;
    }
    if (!old[1] && p->uid[1]) c->effective = 0;
    if (old[1] && !p->uid[1]) c->effective = c->permitted;
}
