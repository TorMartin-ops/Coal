/**
 * @file syscall_unix.c
 * @brief AF_UNIX socket calls: addresses, payload, ancillary data and options across the user boundary.
 */

#include "syscall_internal.h"
#include <kernel/net/unix.h>
#include <kernel/net/socket.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

#define MSG_CMSG_CLOEXEC 0x40000000
#define MSG_CTRUNC       0x08
#define MSG_TRUNC        0x20
#define UX_MAX_PAYLOAD   (1u << 20)
#define UX_IOV_MAX       1024
#define CMSG_HDR         16
#define CMSG_ALIGN(n)    (((n) + 7) & ~(size_t)7)

struct cmsghdr_k { size_t len; int32_t level, type; };

sys_file_t *ux_file(uint32_t fd) {
    sys_file_t *sf = sys_file_get((int)fd);

    if (sf && !unix_is_socket(sf)) { sys_file_put(sf); return NULL; }
    return sf;
}

static long copy_addr_in(uintptr_t uaddr, uint32_t len, uint8_t *k) {
    if (len > UNIX_ADDR_MAX) return -EINVAL;
    return copy_from_user(k, (const void *)uaddr, len) ? -EFAULT : 0;
}

/* Stores the address and its true length through the user's (addr, addrlen) pair; both may be NULL. */
static long addr_out(uintptr_t uaddr, uintptr_t ulen, const uint8_t *k, size_t klen) {
    uint32_t len, full = (uint32_t)klen;

    if (!uaddr || !ulen) return 0;
    if (copy_from_user(&len, (const void *)ulen, sizeof(len)) != 0) return -EFAULT;
    if ((int32_t)len < 0) return -EINVAL;
    if (copy_to_user((void *)uaddr, k, len < full ? len : full) != 0 || copy_to_user((void *)ulen, &full, sizeof(full)) != 0) return -EFAULT;
    return 0;
}

long ux_bind(sys_file_t *sf, uintptr_t uaddr, uint32_t len) {
    uint8_t k[UNIX_ADDR_MAX];
    long r = copy_addr_in(uaddr, len, k);

    return r ? r : unix_bind(sf, k, len);
}

long ux_connect(sys_file_t *sf, uintptr_t uaddr, uint32_t len) {
    uint8_t k[UNIX_ADDR_MAX];
    long r = copy_addr_in(uaddr, len, k);

    return r ? r : unix_connect(sf, k, len);
}

long ux_accept(sys_file_t *sf, uintptr_t uaddr, uintptr_t ulen, uint32_t flags) {
    uint8_t k[UNIX_ADDR_MAX];
    size_t klen = 0;
    uint32_t have;
    long r;

    if (uaddr && ulen) {                            /* a bad address length fails before a connection is taken */
        if (copy_from_user(&have, (const void *)ulen, sizeof(have)) != 0) return -EFAULT;
        if ((int32_t)have < 0) return -EINVAL;
    }
    r = unix_accept(sf, (int)flags, k, &klen);
    if (r >= 0 && addr_out(uaddr, ulen, k, klen) != 0) { sys_close((int)r); return -EFAULT; }
    return r;
}

long ux_name(sys_file_t *sf, uintptr_t uaddr, uintptr_t ulen, bool peer) {
    uint8_t k[UNIX_ADDR_MAX];
    size_t klen = 0;
    long r = unix_getname(sf, peer, k, &klen);

    return r ? r : addr_out(uaddr, ulen, k, klen);
}

long ux_sendto(sys_file_t *sf, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uint32_t alen) {
    uint8_t ka[UNIX_ADDR_MAX];
    uint8_t *kbuf;
    size_t limit;
    long r;


    if (uaddr) { r = copy_addr_in(uaddr, alen, ka); if (r) return r; }
    if (unix_msg_limit(sf, &limit) == 0 && len > limit) return -EMSGSIZE;
    if (len > UX_MAX_PAYLOAD) len = UX_MAX_PAYLOAD;
    kbuf = kmalloc(len ? len : 1);
    if (!kbuf) return -ENOMEM;
    r = copy_from_user(kbuf, (const void *)buf, len) ? -EFAULT : unix_send(sf, kbuf, len, (int)flags, uaddr ? ka : NULL, alen, NULL);
    kfree(kbuf);
    return r;
}

long ux_recvfrom(sys_file_t *sf, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uintptr_t ulen) {
    uint8_t ka[UNIX_ADDR_MAX];
    size_t klen = 0;
    uint8_t *kbuf;
    long r;

    if (uaddr && ulen) {
        uint32_t have;

        if (copy_from_user(&have, (const void *)ulen, sizeof(have)) != 0) return -EFAULT;
        if ((int32_t)have < 0) return -EINVAL;
    }
    if (len > UX_MAX_PAYLOAD) len = UX_MAX_PAYLOAD;
    kbuf = kmalloc(len ? len : 1);
    if (!kbuf) return -ENOMEM;
    r = unix_recv(sf, kbuf, len, (int)flags, ka, &klen, NULL, NULL);
    if (r > 0 && copy_to_user((void *)buf, kbuf, (size_t)r < len ? (size_t)r : len) != 0) r = -EFAULT;
    kfree(kbuf);
    if (r >= 0 && uaddr) addr_out(uaddr, ulen, ka, klen);
    return r;
}

//============================================================================
// sendmsg / recvmsg
//============================================================================

/* Parses the control messages of a sendmsg into ctl (descriptors referenced). */
static long parse_control(uintptr_t ucontrol, size_t clen, struct unix_ctl *ctl) {
    uint8_t *k;
    size_t off = 0;
    long r = 0;
    pcb_t *p = get_current_process();

    if (!ucontrol || !clen) return 0;
    if (clen > 4096) return -ENOBUFS;
    k = kmalloc(clen);
    if (!k) return -ENOMEM;
    if (copy_from_user(k, (const void *)ucontrol, clen) != 0) { kfree(k); return -EFAULT; }
    while (off + CMSG_HDR <= clen) {
        struct cmsghdr_k h;

        memcpy(&h, k + off, sizeof(h));
        if (h.len < CMSG_HDR || h.len > clen - off) { r = -EINVAL; break; }     /* off <= clen here: no wrap */
        if (h.level == SOL_SOCKET && h.type == SCM_RIGHTS) {
            size_t n = (h.len - CMSG_HDR) / sizeof(int32_t);

            if (ctl->nfiles + n > UNIX_MAX_FDS) { r = -EINVAL; break; }
            for (size_t i = 0; i < n; i++) {
                int32_t fd;
                sys_file_t *f;

                memcpy(&fd, k + off + CMSG_HDR + i * sizeof(fd), sizeof(fd));
                f = sys_file_get(fd);
                if (!f) { r = -EBADF; break; }
                if (f->vfs_file->flags & O_PATH) { sys_file_put(f); r = -EBADF; break; }
                ctl->files[ctl->nfiles++] = f;
            }
            if (r) break;
        } else if (h.level == SOL_SOCKET && h.type == SCM_CREDENTIALS) {
            struct ucred c;

            if (h.len < CMSG_HDR + sizeof(c)) { r = -EINVAL; break; }
            memcpy(&c, k + off + CMSG_HDR, sizeof(c));
            {
                bool uid_ok = capable(CAP_SETUID) || c.uid == p->uid[0] || c.uid == p->uid[1] || c.uid == p->uid[2];
                bool gid_ok = capable(CAP_SETGID) || c.gid == p->gid[0] || c.gid == p->gid[1] || c.gid == p->gid[2];

                if ((c.pid != (int32_t)p->pid && !capable(CAP_SYS_ADMIN)) || !uid_ok || !gid_ok) { r = -EPERM; break; }
            }
            ctl->cred = c;
            ctl->has_cred = true;
        } else {
            r = -EINVAL;
            break;
        }
        off += CMSG_ALIGN(h.len);
    }
    kfree(k);
    if (r) unix_ctl_release(ctl);
    return r;
}

long ux_sendmsg(sys_file_t *sf, uintptr_t umsg, uint32_t flags) {
    struct linux_msghdr m;
    struct linux_iovec *iov;
    struct unix_ctl *ctl;
    uint8_t ka[UNIX_ADDR_MAX];
    uint8_t *kbuf;
    size_t total = 0, pos = 0, limit;
    long r;

    if (copy_from_user(&m, (const void *)umsg, sizeof(m)) != 0) return -EFAULT;
    if (m.iovlen > UX_IOV_MAX) return -EMSGSIZE;
    if (m.name) { r = copy_addr_in(m.name, m.namelen, ka); if (r) return r; }
    iov = kmalloc(sizeof(*iov) * (m.iovlen ? m.iovlen : 1));
    ctl = kmalloc(sizeof(*ctl));
    if (!iov || !ctl) { kfree(iov); kfree(ctl); return -ENOMEM; }
    ctl->nfiles = 0;
    ctl->has_cred = false;
    r = m.iovlen && copy_from_user(iov, (const void *)m.iov, m.iovlen * sizeof(*iov)) != 0 ? -EFAULT : 0;
    for (size_t i = 0; !r && i < m.iovlen; i++) {
        if ((int64_t)iov[i].iov_len < 0) r = -EINVAL;
        total += iov[i].iov_len;
        if (total > UX_MAX_PAYLOAD) total = UX_MAX_PAYLOAD;
    }
    if (!r && unix_msg_limit(sf, &limit) == 0) {
        size_t raw = 0;

        for (size_t i = 0; i < m.iovlen; i++) raw += iov[i].iov_len;
        if (raw > limit) r = -EMSGSIZE;
    }
    if (!r) r = parse_control(m.control, m.controllen, ctl);
    if (r) { kfree(iov); kfree(ctl); return r; }
    kbuf = kmalloc(total ? total : 1);
    if (!kbuf) r = -ENOMEM;
    for (size_t i = 0; !r && i < m.iovlen && pos < total; i++) {
        size_t n = iov[i].iov_len < total - pos ? iov[i].iov_len : total - pos;

        if (copy_from_user(kbuf + pos, (const void *)iov[i].iov_base, n) != 0) r = -EFAULT;
        pos += n;
    }
    if (!r) r = unix_send(sf, kbuf, pos, (int)flags, m.name ? ka : NULL, m.namelen, ctl);
    unix_ctl_release(ctl);
    kfree(kbuf);
    kfree(iov);
    kfree(ctl);
    return r;
}

long ux_recvmsg(sys_file_t *sf, uintptr_t umsg, uint32_t flags) {
    struct linux_msghdr m;
    struct linux_iovec *iov;
    struct unix_ctl *ctl;
    uint8_t ka[UNIX_ADDR_MAX];
    uint8_t *kbuf = NULL, *cbuf = NULL;
    size_t total = 0, klen = 0, coff = 0, cbsize = 0, got;
    int mflags = 0, out_flags = 0;
    long r;

    if (copy_from_user(&m, (const void *)umsg, sizeof(m)) != 0) return -EFAULT;
    if (m.iovlen > UX_IOV_MAX) return -EMSGSIZE;
    iov = kmalloc(sizeof(*iov) * (m.iovlen ? m.iovlen : 1));
    ctl = kmalloc(sizeof(*ctl));
    if (!iov || !ctl) { kfree(iov); kfree(ctl); return -ENOMEM; }
    ctl->nfiles = 0;
    ctl->has_cred = false;
    r = m.iovlen && copy_from_user(iov, (const void *)m.iov, m.iovlen * sizeof(*iov)) != 0 ? -EFAULT : 0;
    for (size_t i = 0; !r && i < m.iovlen; i++) {
        if ((int64_t)iov[i].iov_len < 0) r = -EINVAL;
        total += iov[i].iov_len;
        if (total > UX_MAX_PAYLOAD) total = UX_MAX_PAYLOAD;
    }
    if (!r) { kbuf = kmalloc(total ? total : 1); if (!kbuf) r = -ENOMEM; }
    if (r) goto out;
    r = unix_recv(sf, kbuf, total, (int)(flags & ~(uint32_t)MSG_CMSG_CLOEXEC), ka, &klen, ctl, &mflags);
    if (r < 0) goto out;
    got = (size_t)r < total ? (size_t)r : total;
    if (flags & MSG_TRUNC) { if (r > (long)total) got = total; }
    for (size_t i = 0, pos = 0; i < m.iovlen && pos < got; i++) {
        size_t n = iov[i].iov_len < got - pos ? iov[i].iov_len : got - pos;

        if (copy_to_user((void *)iov[i].iov_base, kbuf + pos, n) != 0) { r = -EFAULT; break; }
        pos += n;
    }
    if (r < 0) goto out;
    out_flags = mflags;
    if (m.iovlen && got < (size_t)(r > 0 ? (r < (long)total ? r : (long)total) : 0)) out_flags |= MSG_TRUNC;
    /* the sender's name */
    if (m.name) {
        uint32_t nl = 0, have = m.namelen;

        if (klen) { nl = (uint32_t)klen; if (copy_to_user((void *)m.name, ka, have < nl ? have : nl) != 0) r = -EFAULT; }
        if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, namelen), &nl, sizeof(nl)) != 0) r = -EFAULT;
    }
    /* control messages: credentials first, then descriptors. The buffer is zeroed so that padding leaks nothing. */
    if (m.control && m.controllen) {
        size_t need = CMSG_ALIGN(CMSG_HDR + sizeof(struct ucred)) + CMSG_ALIGN(CMSG_HDR + UNIX_MAX_FDS * sizeof(int32_t));
        size_t size = m.controllen < need ? m.controllen : need;

        cbuf = kmalloc(size);
        if (cbuf) memset(cbuf, 0, size);
        cbsize = cbuf ? size : 0;
    }
    if (ctl->has_cred) {
        if (coff + CMSG_HDR + sizeof(struct ucred) <= cbsize) {
            struct cmsghdr_k h = { CMSG_HDR + sizeof(struct ucred), SOL_SOCKET, SCM_CREDENTIALS };

            memcpy(cbuf + coff, &h, sizeof(h));
            memcpy(cbuf + coff + CMSG_HDR, &ctl->cred, sizeof(ctl->cred));
            coff += CMSG_ALIGN(h.len);
        } else out_flags |= MSG_CTRUNC;
    }
    if (ctl->nfiles) {
        size_t room = cbsize > coff + CMSG_HDR ? (cbsize - coff - CMSG_HDR) / sizeof(int32_t) : 0;
        size_t want = (size_t)ctl->nfiles < room ? (size_t)ctl->nfiles : room, i;

        for (i = 0; i < want; i++) {                    /* a descriptor that cannot be installed ends the list */
            int32_t fd = sys_install_sfile(ctl->files[i], (flags & MSG_CMSG_CLOEXEC) != 0);

            ctl->files[i] = NULL;                       /* installed, or released by the failed install */
            if (fd < 0) break;
            memcpy(cbuf + coff + CMSG_HDR + i * sizeof(fd), &fd, sizeof(fd));
        }
        if (i < (size_t)ctl->nfiles) out_flags |= MSG_CTRUNC;
        if (i) {
            struct cmsghdr_k h = { CMSG_HDR + i * sizeof(int32_t), SOL_SOCKET, SCM_RIGHTS };

            memcpy(cbuf + coff, &h, sizeof(h));
            coff += CMSG_ALIGN(h.len);
        }
        for (i = 0; i < (size_t)ctl->nfiles; i++)
            if (ctl->files[i]) sys_file_put(ctl->files[i]);
        ctl->nfiles = 0;
    }
    if (cbuf && coff && copy_to_user((void *)m.control, cbuf, coff) != 0) r = -EFAULT;
    if (m.control || m.controllen) {
        size_t cl = coff;

        if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, controllen), &cl, sizeof(cl)) != 0) r = -EFAULT;
    }
    if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, flags), &out_flags, sizeof(out_flags)) != 0) r = -EFAULT;
out:
    unix_ctl_release(ctl);
    kfree(cbuf);
    kfree(kbuf);
    kfree(iov);
    kfree(ctl);
    return r;
}

long ux_setsockopt(sys_file_t *sf, int level, int name, uintptr_t uval, uint32_t len) {
    uint8_t val[32];

    if (len > sizeof(val)) return -EINVAL;
    if (len && copy_from_user(val, (const void *)uval, len) != 0) return -EFAULT;
    return unix_setopt(sf, level, name, val, len);
}

long ux_getsockopt(sys_file_t *sf, int level, int name, uintptr_t uval, uintptr_t ulen) {
    uint8_t val[32];
    uint32_t len;
    size_t n;
    long r;

    if (copy_from_user(&len, (const void *)ulen, sizeof(len)) != 0) return -EFAULT;
    if ((int32_t)len < 0) return -EINVAL;
    n = len < sizeof(val) ? len : sizeof(val);
    r = unix_getopt(sf, level, name, val, &n);
    if (r) return r;
    len = (uint32_t)n;
    return copy_to_user((void *)uval, val, n) != 0 || copy_to_user((void *)ulen, &len, sizeof(len)) != 0 ? -EFAULT : 0;
}
