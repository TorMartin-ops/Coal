/**
 * @file syscall_socket.c
 * @brief Socket system calls: the direct socket calls.
 *
 * Marshals sockaddr, msghdr, iovec and option values across the user boundary
 * and forwards to kernel/net/socket.c, which only sees kernel buffers.
 */

#include "syscall_internal.h"
#include <kernel/net/socket.h>
#include <kernel/net/net.h>
#include <kernel/net/unix.h>
#include <kernel/cpu/linux_abi.h>
#include <kernel/drivers/timer/clock.h>
#include <kernel/memory/kmalloc.h>
#include <kernel/lib/string.h>

#define SEND_CHUNK  4096
#define OPT_MAX     64
#define UIO_MAXIOV  1024
#define MSG_TOTAL_MAX ((size_t)0x7FFFFFFF)       /* more in one message is cut off, as on Linux */
#define MSG_CTRUNC  0x08
#define MSG_WAITFORONE 0x10000


/* The socket behind fd, with a reference held in *sf (release with sys_file_put). */
static struct sock *grab(uint32_t fd, sys_file_t **sf, long *err) {
    *sf = sys_file_get((int)fd);
    if (!*sf) { *err = -EBADF; return NULL; }
    struct sock *s = sock_of(*sf);
    if (!s) { sys_file_put(*sf); *err = -ENOTSOCK; }
    return s;
}

static long get_addr(uintptr_t uaddr, uint32_t len, struct sockaddr_in *sa) {
    if (len < sizeof(*sa)) return -EINVAL;
    if (copy_from_user(sa, (const void *)uaddr, sizeof(*sa)) != 0) return -EFAULT;
    return sa->sin_family == AF_INET ? 0 : -EAFNOSUPPORT;
}

/* Stores sa and its length through the user's (addr, addrlen) pair; both may be NULL. */
static long put_addr(uintptr_t uaddr, uintptr_t ulen, const struct sockaddr_in *sa) {
    uint32_t len;

    if (!uaddr || !ulen) return 0;
    if (copy_from_user(&len, (const void *)ulen, sizeof(len)) != 0) return -EFAULT;
    uint32_t n = len < sizeof(*sa) ? len : sizeof(*sa), full = sizeof(*sa);
    if (copy_to_user((void *)uaddr, sa, n) != 0 || copy_to_user((void *)ulen, &full, sizeof(full)) != 0) return -EFAULT;
    return 0;
}

/* Protocols behind struct sock_ops take the sockaddr as it came from user space. */
#define RAW_ADDR_MAX 32

static long get_raw_addr(uintptr_t uaddr, uint32_t len, uint8_t *kaddr, size_t *klen) {
    if (len > RAW_ADDR_MAX) return -EINVAL;
    *klen = len;
    return copy_from_user(kaddr, (const void *)uaddr, len) ? -EFAULT : 0;
}

/* Like put_addr() for a raw sockaddr of klen bytes. */
static long put_raw_addr(uintptr_t uaddr, uintptr_t ulen, const uint8_t *kaddr, size_t klen) {
    uint32_t len, full = (uint32_t)klen;

    if (!uaddr || !ulen) return 0;
    if (copy_from_user(&len, (const void *)ulen, sizeof(len)) != 0) return -EFAULT;
    if (copy_to_user((void *)uaddr, kaddr, MIN(len, full)) != 0 || copy_to_user((void *)ulen, &full, sizeof(full)) != 0) return -EFAULT;
    return 0;
}

/* Sends len user bytes in chunks; a stream is written completely unless the socket is non-blocking. */
static long send_user(struct sock *s, uintptr_t ubuf, size_t len, int flags, const struct sockaddr_in *to) {
    long total = 0;
    size_t chunk = len < SEND_CHUNK ? len : SEND_CHUNK;
    uint8_t *kbuf = kmalloc(chunk ? chunk : 1);

    if (!kbuf) return -ENOMEM;
    do {
        size_t n = len - total < chunk ? len - total : chunk;
        long r = copy_from_user(kbuf, (const char *)ubuf + total, n) ? -EFAULT : sock_send(s, kbuf, n, flags, to);
        if (r < 0) { if (!total) total = r; break; }
        total += r;
        if ((size_t)r < n || s->type != SOCK_STREAM) break;
    } while ((size_t)total < len);
    kfree(kbuf);
    return total;
}

static long recv_user(struct sock *s, uintptr_t ubuf, size_t len, int flags, struct sockaddr_in *from) {
    size_t n = len < SEND_CHUNK ? len : SEND_CHUNK;
    uint8_t *kbuf = kmalloc(n ? n : 1);
    long r;

    if (!kbuf) return -ENOMEM;
    if ((flags & MSG_ERRQUEUE) && !s->ops) {
        struct sock_icmp_err ee;
        r = sock_recv_err(s, kbuf, n, from, &ee);
        if (r > (long)n && !(flags & MSG_TRUNC)) r = (long)n;
    } else {
        r = sock_recv(s, kbuf, n, flags, from);
    }
    if (r > 0 && copy_to_user((void *)ubuf, kbuf, MIN((size_t)r, n)) != 0) r = -EFAULT;     /* MSG_TRUNC: r can be more than n */
    kfree(kbuf);
    return r;
}

long sc_socket(uint32_t domain, uint32_t type, uint32_t protocol) {
    long fd;

    if (domain == AF_UNIX) return unix_create((int)type, (int)protocol);
    fd = sock_create((int)domain, (int)type, (int)protocol);
    if (fd >= 0 && (type & SOCK_CLOEXEC)) sys_set_cloexec((int)fd, true);
    return fd;
}

long sc_socketpair(uint32_t domain, uint32_t type, uint32_t protocol, uintptr_t usv) {
    int fds[2];
    long r;

    if (domain != AF_UNIX) return -EAFNOSUPPORT;
    r = unix_socketpair((int)type, (int)protocol, fds);
    if (r < 0) return r;
    if (copy_to_user((void *)usv, fds, sizeof(fds)) != 0) {
        sys_close(fds[0]);
        sys_close(fds[1]);
        return -EFAULT;
    }
    return 0;
}

long sc_bind(uint32_t fd, uintptr_t uaddr, uint32_t len) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_bind(us, uaddr, len); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (s->ops) {
        uint8_t raw[RAW_ADDR_MAX];
        size_t rlen;
        r = get_raw_addr(uaddr, len, raw, &rlen);
        if (!r) r = s->ops->bind(s, raw, rlen);
    } else {
        r = get_addr(uaddr, len, &sa);
        if (!r) r = sock_bind(s, ntohl(sa.sin_addr), ntohs(sa.sin_port));
    }
    sys_file_put(sf);
    return r;
}

long sc_connect(uint32_t fd, uintptr_t uaddr, uint32_t len) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_connect(us, uaddr, len); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (s->ops) {
        uint8_t raw[RAW_ADDR_MAX];
        size_t rlen;
        r = get_raw_addr(uaddr, len, raw, &rlen);
        if (!r) r = s->ops->connect(s, raw, rlen);
    } else {
        uint16_t family;
        if (s->type == SOCK_DGRAM && len >= sizeof(family) && copy_from_user(&family, (const void *)uaddr, sizeof(family)) == 0 && family == AF_UNSPEC) {
            sock_disconnect(s);
        } else {
            r = get_addr(uaddr, len, &sa);
            if (!r) r = sock_connect(s, ntohl(sa.sin_addr), ntohs(sa.sin_port));
        }
    }
    sys_file_put(sf);
    return r;
}

long sc_listen(uint32_t fd, uint32_t backlog) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = unix_listen(us, (int)backlog); sys_file_put(us); return ur; } }
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    r = sock_listen(s, (int)backlog);
    sys_file_put(sf);
    return r;
}

long sc_accept4(uint32_t fd, uintptr_t uaddr, uintptr_t ulen, uint32_t flags) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_accept(us, uaddr, ulen, flags); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    uint32_t addr;
    uint16_t port;
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    uint8_t raw[RAW_ADDR_MAX];
    size_t rlen = 0;
    if (flags & ~(uint32_t)(SOCK_NONBLOCK | SOCK_CLOEXEC)) r = -EINVAL;
    else if (s->ops) r = s->ops->accept(s, (int)flags, raw, &rlen);
    else r = sock_accept(s, &addr, &port, (int)flags);
    sys_file_put(sf);
    if (r < 0) return r;
    if (flags & SOCK_CLOEXEC) sys_set_cloexec((int)r, true);
    if (rlen) {
        put_raw_addr(uaddr, ulen, raw, rlen);
    } else {
        sa = (struct sockaddr_in){ AF_INET, htons(port), htonl(addr), { 0 } };
        put_addr(uaddr, ulen, &sa);
    }
    return r;
}

static long name_of(uint32_t fd, uintptr_t uaddr, uintptr_t ulen, bool peer) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_name(us, uaddr, ulen, peer); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (s->ops) {
        uint8_t raw[RAW_ADDR_MAX];
        size_t rlen;
        r = s->ops->name(s, peer, raw, &rlen);
        if (!r) r = put_raw_addr(uaddr, ulen, raw, rlen);
    } else if (peer && !s->connected && !s->tcp) r = -ENOTCONN;
    else { sock_name(s, peer, &sa); r = put_addr(uaddr, ulen, &sa); }
    sys_file_put(sf);
    return r;
}

long sc_getsockname(uint32_t fd, uintptr_t uaddr, uintptr_t ulen) { return name_of(fd, uaddr, ulen, false); }
long sc_getpeername(uint32_t fd, uintptr_t uaddr, uintptr_t ulen) { return name_of(fd, uaddr, ulen, true); }

long sc_sendto(uint32_t fd, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uint32_t alen) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_sendto(us, buf, len, flags, uaddr, alen); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (uaddr && !s->ops && (r = get_addr(uaddr, alen, &sa)) != 0) { sys_file_put(sf); return r; }
    r = send_user(s, buf, len, (int)flags, uaddr && !s->ops ? &sa : NULL);
    sys_file_put(sf);
    return r;
}

long sc_recvfrom(uint32_t fd, uintptr_t buf, size_t len, uint32_t flags, uintptr_t uaddr, uintptr_t ulen) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_recvfrom(us, buf, len, flags, uaddr, ulen); sys_file_put(us); return ur; } }
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    r = recv_user(s, buf, len, (int)flags, uaddr && !s->ops ? &sa : NULL);
    sys_file_put(sf);
    if (r >= 0 && uaddr && !s->ops) put_addr(uaddr, ulen, &sa);
    return r;
}

/* The message header and its buffers, both copied from user space; *iov is freed by the caller. *total is the sum of the lengths. */
static long load_msg(uintptr_t umsg, struct linux_msghdr *m, struct linux_iovec **iov, size_t *total) {
    *iov = NULL;
    *total = 0;
    if (copy_from_user(m, (const void *)umsg, sizeof(*m)) != 0) return -EFAULT;
    if (m->iovlen > UIO_MAXIOV) return -EMSGSIZE;
    if (!m->iovlen) return 0;
    *iov = kmalloc(m->iovlen * sizeof(**iov));
    if (!*iov) return -ENOMEM;
    if (copy_from_user(*iov, (const void *)m->iov, m->iovlen * sizeof(**iov)) != 0) return -EFAULT;
    for (size_t i = 0; i < m->iovlen; i++) {
        if ((int64_t)(*iov)[i].iov_len < 0) return -EINVAL;
        *total += (*iov)[i].iov_len < MSG_TOTAL_MAX - *total ? (*iov)[i].iov_len : MSG_TOTAL_MAX - *total;
    }
    return 0;
}

/* One datagram out of all the buffers. */
static long send_gathered(struct sock *s, const struct linux_msghdr *m, const struct linux_iovec *iov, size_t total, int flags,
                          const struct sockaddr_in *to) {
    size_t pos = 0;
    long r = 0;

    if (total > 0xFFFF) return -EMSGSIZE;
    uint8_t *kbuf = kmalloc(total ? total : 1);
    if (!kbuf) return -ENOMEM;
    for (size_t i = 0; !r && i < m->iovlen; i++) {
        if (copy_from_user(kbuf + pos, (const void *)iov[i].iov_base, iov[i].iov_len) != 0) r = -EFAULT;
        pos += iov[i].iov_len;
    }
    if (!r) r = sock_send(s, kbuf, total, flags, to);
    kfree(kbuf);
    return r;
}

static long inet_sendmsg(struct sock *s, uintptr_t umsg, uint32_t flags) {
    struct linux_msghdr m;
    struct linux_iovec *iov;
    struct sockaddr_in sa = { 0 };
    size_t len;
    long total = 0, r = load_msg(umsg, &m, &iov, &len);

    if (!m.namelen) m.name = 0;                     /* no address, as on Linux */
    if (!r && m.name) r = get_addr(m.name, m.namelen, &sa);
    if (!r && s->type != SOCK_STREAM) {
        total = send_gathered(s, &m, iov, len, (int)flags, m.name ? &sa : NULL);
    } else {
        for (size_t i = 0; !r && i < m.iovlen; i++) {
            long n = send_user(s, iov[i].iov_base, iov[i].iov_len, (int)flags, NULL);
            if (n < 0) { if (!total) total = n; break; }
            total += n;
            if ((size_t)n < iov[i].iov_len) break;
        }
    }
    kfree(iov);
    return r ? r : total;
}

/* The control message that tells which ICMP error a datagram met (IP_RECVERR). */
struct recverr_cmsg {
    size_t   len;
    int32_t  level, type;
    uint32_t ee_errno;
    uint8_t  ee_origin, ee_type, ee_code, ee_pad;
    uint32_t ee_info, ee_data;
    struct sockaddr_in offender;
};

static long inet_recvmsg(struct sock *s, uintptr_t umsg, uint32_t flags) {
    struct linux_msghdr m;
    struct linux_iovec *iov;
    struct sockaddr_in sa = { 0 };                 /* copied out even when nothing filled it */
    struct sock_icmp_err ee = { 0 };
    uint32_t out_flags = 0;
    size_t len, clen = 0;
    long r = load_msg(umsg, &m, &iov, &len);

    if (r) { kfree(iov); return r; }
    if (len > SEND_CHUNK) len = SEND_CHUNK;         /* a datagram is never longer; a stream gives the rest to the next call */
    uint8_t *kbuf = kmalloc(len ? len : 1);
    if (!kbuf) { kfree(iov); return -ENOMEM; }
    bool stream = s->type == SOCK_STREAM, errq = !s->ops && (flags & MSG_ERRQUEUE);
    if (errq) r = sock_recv_err(s, kbuf, len, &sa, &ee);
    else r = sock_recv(s, kbuf, len, (int)(stream ? flags : flags | MSG_TRUNC), &sa);
    size_t got = r < 0 ? 0 : (size_t)r < len ? (size_t)r : len;
    for (size_t i = 0, pos = 0; r >= 0 && pos < got; i++) {
        size_t n = iov[i].iov_len < got - pos ? iov[i].iov_len : got - pos;
        if (copy_to_user((void *)iov[i].iov_base, kbuf + pos, n) != 0) r = -EFAULT;
        pos += n;
    }
    kfree(kbuf);
    kfree(iov);
    if (r < 0) return r;
    if (!stream && (size_t)r > len) {               /* the real length is only for those who ask */
        out_flags |= MSG_TRUNC;
        if (!(flags & MSG_TRUNC)) r = (long)len;
    }
    if (errq) {
        struct recverr_cmsg c = { sizeof(c), IPPROTO_IP, IP_RECVERR, ee.err, SO_EE_ORIGIN_ICMP, ee.type, ee.code, 0, 0, 0,
                                  { AF_INET, 0, htonl(ee.offender), { 0 } } };
        out_flags |= MSG_ERRQUEUE;
        clen = m.control ? MIN(m.controllen, sizeof(c)) : 0;
        if (clen < 16) clen = 0;                    /* no room for a header: nothing is stored */
        if (clen < sizeof(c)) out_flags |= MSG_CTRUNC;
        if (clen) c.len = clen;
        if (copy_to_user((void *)m.control, &c, clen) != 0) return -EFAULT;
    }
    if (m.name && sa.sin_family == AF_INET) {
        r = put_addr(m.name, umsg + offsetof(struct linux_msghdr, namelen), &sa) ? -EFAULT : r;
    } else if (m.name) {                            /* no sender was recorded: an empty name, as Linux reports for a stream */
        uint32_t none = 0;
        if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, namelen), &none, sizeof(none)) != 0) return -EFAULT;
    }
    if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, controllen), &clen, sizeof(clen)) != 0) return -EFAULT;
    if (copy_to_user((char *)umsg + offsetof(struct linux_msghdr, flags), &out_flags, sizeof(out_flags)) != 0) return -EFAULT;
    return r;
}

/* A socket of any family with a reference held, or NULL and the errno. */
static sys_file_t *any_socket(uint32_t fd, long *err) {
    sys_file_t *sf = ux_file(fd);

    return sf || grab(fd, &sf, err) ? sf : NULL;
}

static long send_one(sys_file_t *sf, uintptr_t umsg, uint32_t flags) {
    struct sock *s = sock_of(sf);
    return s ? inet_sendmsg(s, umsg, flags) : ux_sendmsg(sf, umsg, flags);
}

static long recv_one(sys_file_t *sf, uintptr_t umsg, uint32_t flags) {
    struct sock *s = sock_of(sf);
    return s ? inet_recvmsg(s, umsg, flags) : ux_recvmsg(sf, umsg, flags);
}

long sc_sendmsg(uint32_t fd, uintptr_t umsg, uint32_t flags) {
    long r = 0;
    sys_file_t *sf = any_socket(fd, &r);

    if (!sf) return r;
    r = send_one(sf, umsg, flags);
    sys_file_put(sf);
    return r;
}

long sc_recvmsg(uint32_t fd, uintptr_t umsg, uint32_t flags) {
    long r = 0;
    sys_file_t *sf = any_socket(fd, &r);

    if (!sf) return r;
    r = recv_one(sf, umsg, flags);
    sys_file_put(sf);
    return r;
}

struct linux_mmsghdr { struct linux_msghdr hdr; uint32_t len, pad; };

/* The length of message i, stored where the caller of the mmsg calls finds it. */
static long put_msg_len(uintptr_t uvec, uint32_t i, long len) {
    uint32_t n = (uint32_t)len;
    return copy_to_user((char *)uvec + i * sizeof(struct linux_mmsghdr) + offsetof(struct linux_mmsghdr, len), &n, sizeof(n)) ? -EFAULT : 0;
}

/* Messages sent before an error count as success; the error is lost, as on Linux. */
long sc_sendmmsg(uint32_t fd, uintptr_t uvec, uint32_t vlen, uint32_t flags) {
    long r = 0;
    uint32_t done = 0;
    sys_file_t *sf = any_socket(fd, &r);

    if (!sf) return r;
    if (vlen > UIO_MAXIOV) vlen = UIO_MAXIOV;
    while (done < vlen) {
        r = send_one(sf, uvec + done * sizeof(struct linux_mmsghdr), flags);
        if (r >= 0) r = put_msg_len(uvec, done, r);
        if (r < 0) break;
        done++;
    }
    sys_file_put(sf);
    return done ? (long)done : r;
}

/* The timeout is looked at after each message only, as on Linux: a call with nothing to receive waits for the first one
 * whatever the timeout says. */
long sc_recvmmsg(uint32_t fd, uintptr_t uvec, uint32_t vlen, uint32_t flags, uintptr_t utimeout) {
    struct linux_timespec ts;
    uint64_t end = 0, left = 0;
    long r = 0;
    uint32_t done = 0;

    if (utimeout) {
        if (copy_from_user(&ts, (const void *)utimeout, sizeof(ts)) != 0) return -EFAULT;
        if (ts.tv_sec < 0 || (uint64_t)ts.tv_nsec >= 1000000000u) return -EINVAL;
        left = ts.tv_sec > 1000000000 ? 1000000000ull * 1000000000u : (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
        end = clock_monotonic_ns() + left;
    }
    sys_file_t *sf = any_socket(fd, &r);
    if (!sf) return r;
    if (vlen > UIO_MAXIOV) vlen = UIO_MAXIOV;
    while (done < vlen) {
        r = recv_one(sf, uvec + done * sizeof(struct linux_mmsghdr), flags & ~(uint32_t)MSG_WAITFORONE);
        if (r >= 0) r = put_msg_len(uvec, done, r);
        if (r < 0) break;
        done++;
        if (flags & MSG_WAITFORONE) flags |= MSG_DONTWAIT;
        if (utimeout) {
            uint64_t now = clock_monotonic_ns();
            left = now < end ? end - now : 0;
            if (!left) break;
        }
    }
    struct sock *s = sock_of(sf);
    if (done && r < 0 && r != -EAGAIN && s && s->type == SOCK_DGRAM && !s->ops) s->err = (int)-r;      /* the next call reports it */
    sys_file_put(sf);
    if (!done) return r;
    if (utimeout) {
        ts = (struct linux_timespec){ (int64_t)(left / 1000000000u), (int64_t)(left % 1000000000u) };
        if (copy_to_user((void *)utimeout, &ts, sizeof(ts)) != 0) return -EFAULT;
    }
    return (long)done;
}

long sc_shutdown(uint32_t fd, uint32_t how) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = unix_shutdown(us, (int)how); sys_file_put(us); return ur; } }
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    r = sock_shutdown(s, (int)how);
    sys_file_put(sf);
    return r;
}

long sc_setsockopt(uint32_t fd, int level, int name, uintptr_t uval, uint32_t len) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_setsockopt(us, level, name, uval, len); sys_file_put(us); return ur; } }
    uint8_t val[OPT_MAX];
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (len > OPT_MAX) r = -EINVAL;
    else if (len && copy_from_user(val, (const void *)uval, len) != 0) r = -EFAULT;
    else r = sock_setopt(s, (int)level, (int)name, val, len);
    sys_file_put(sf);
    return r;
}

long sc_getsockopt(uint32_t fd, int level, int name, uintptr_t uval, uintptr_t ulen) {
    { sys_file_t *us = ux_file(fd); if (us) { long ur = ux_getsockopt(us, level, name, uval, ulen); sys_file_put(us); return ur; } }
    uint8_t val[OPT_MAX];
    uint32_t len;
    size_t n;
    sys_file_t *sf;
    long r = 0;
    struct sock *s = grab(fd, &sf, &r);

    if (!s) return r;
    if (copy_from_user(&len, (const void *)ulen, sizeof(len)) != 0) r = -EFAULT;
    else {
        n = len < OPT_MAX ? len : OPT_MAX;
        r = sock_getopt(s, (int)level, (int)name, val, &n);
        len = (uint32_t)n;
        if (!r && (copy_to_user((void *)uval, val, n) != 0 || copy_to_user((void *)ulen, &len, sizeof(len)) != 0)) r = -EFAULT;
    }
    sys_file_put(sf);
    return r;
}

long sc_accept(uint32_t fd, uintptr_t uaddr, uintptr_t ulen) { return sc_accept4(fd, uaddr, ulen, 0); }
