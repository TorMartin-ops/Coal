/* AF_UNIX beyond the basics: SEQPACKET, abstract stream sockets, autobind, credentials, MSG_PEEK/MSG_TRUNC, poll, timeouts. */
#include "trace.h"
#include <sys/un.h>
#include <poll.h>

#define SL(name) (offsetof(struct sockaddr_un, sun_path) + strlen(name) + 1)

static void absaddr(struct sockaddr_un *u, const char *name, socklen_t *len) {
    memset(u, 0, sizeof *u);
    u->sun_family = AF_UNIX;
    memcpy(u->sun_path + 1, name, strlen(name));
    *len = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + strlen(name));
}

static const char *pev(short r) {
    static char b[40];
    b[0] = 0;
    if (r & POLLIN) strcat(b, "IN ");
    if (r & POLLOUT) strcat(b, "OUT ");
    if (r & POLLHUP) strcat(b, "HUP ");
    if (r & POLLERR) strcat(b, "ERR ");
    return b;
}

static long pollone(long fd, short ev) {
    struct pollfd p = { (int)fd, ev, 0 };
    long r = K(SYS_poll, &p, 1, 0);
    return r < 0 ? r : p.revents;
}

#define PL(label, fd, ev) do { long r_ = pollone(fd, ev); if (r_ < 0) tr(label, r_, NULL); else NOTE("%s: %s", label, pev((short)r_)); } while (0)

int main(void) {
    char b[64];
    int sv[2];

    init();
    scratch("usock2");

    /* seqpacket keeps message boundaries and is connection oriented */
    R("socketpair(SEQPACKET)", K(SYS_socketpair, AF_UNIX, SOCK_SEQPACKET, 0, sv));
    R("write(seq 3)", K(SYS_write, sv[0], "abc", 3));
    R("write(seq 2)", K(SYS_write, sv[0], "de", 2));
    PL("poll(seq reader)", sv[1], POLLIN | POLLOUT);
    RF("recv(seq small)", K(SYS_recvfrom, sv[1], b, 2, 0, 0, 0), "\"%.2s\"", b);
    RF("recv(seq next)", K(SYS_recvfrom, sv[1], b, 8, 0, 0, 0), "\"%.2s\"", b);
    R("write(seq peek)", K(SYS_write, sv[0], "xyz", 3));
    RF("recv(MSG_PEEK)", K(SYS_recvfrom, sv[1], b, 8, MSG_PEEK, 0, 0), "\"%.3s\"", b);
    RF("recv(after peek)", K(SYS_recvfrom, sv[1], b, 8, 0, 0, 0), "\"%.3s\"", b);
    R("write(seq trunc)", K(SYS_write, sv[0], "0123456789", 10));
    R("recv(MSG_TRUNC)", K(SYS_recvfrom, sv[1], b, 4, MSG_TRUNC, 0, 0));
    R("recv(DONTWAIT empty)", K(SYS_recvfrom, sv[1], b, 4, MSG_DONTWAIT, 0, 0));
    R("shutdown(SHUT_WR)", K(SYS_shutdown, sv[0], 1));
    R("recv(eof after SHUT_WR)", K(SYS_recvfrom, sv[1], b, 4, 0, 0, 0));
    PL("poll(after peer SHUT_WR)", sv[1], POLLIN);
    R("shutdown(bad how)", K(SYS_shutdown, sv[0], 7));
    R("close(sv0)", K(SYS_close, sv[0]));
    PL("poll(after peer close)", sv[1], POLLIN | POLLOUT);
    K(SYS_close, sv[1]);

    /* abstract namespace stream: autobind, names, listen/accept/connect */
    struct sockaddr_un u, n;
    socklen_t ul, nl;
    long ls = K(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    absaddr(&u, "dtabs2", &ul);
    R("bind(abstract stream)", K(SYS_bind, ls, &u, ul));
    nl = sizeof n;
    RF("getsockname(abstract)", K(SYS_getsockname, ls, &n, &nl), "len=%u first=%d name=%.6s", nl, n.sun_path[0], n.sun_path + 1);
    long l2 = K(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    R("bind(abstract in use)", K(SYS_bind, l2, &u, ul));
    R("bind(already bound)", K(SYS_bind, ls, &u, ul));
    R("listen(unbound)", K(SYS_listen, l2, 1));
    R("accept(not listening)", K(SYS_accept, l2, 0, 0));
    struct sockaddr_un ab_ = { .sun_family = AF_UNIX };
    R("bind(autobind)", K(SYS_bind, l2, &ab_, 2));
    nl = sizeof n;
    RF("getsockname(autobind)", K(SYS_getsockname, l2, &n, &nl), "len=%u first=%d", nl, n.sun_path[0]);
    K(SYS_close, l2);
    R("listen(abstract)", K(SYS_listen, ls, 1));
    PL("poll(listener idle)", ls, POLLIN);
    long cs = K(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    R("connect(abstract)", K(SYS_connect, cs, &u, ul));
    PL("poll(listener pending)", ls, POLLIN);
    nl = sizeof n;
    long as = K(SYS_accept, ls, &n, &nl);
    tr("accept(abstract)", as >= 0 ? 0 : as, NULL);
    NOTE("accepted peer is unnamed: %s", yn(nl == 2));
    nl = sizeof n;
    RF("getsockname(accepted)", K(SYS_getsockname, as, &n, &nl), "len=%u name=%.6s", nl, n.sun_path + 1);
    nl = sizeof n;
    R("getpeername(unbound client)", K(SYS_getpeername, as, &n, &nl));
    NOTE("peer address length %u", nl);
    long extra = K(SYS_socket, AF_UNIX, SOCK_STREAM, 0);
    R("connect(backlog 1: second)", K(SYS_connect, extra, &u, ul));
    long third = K(SYS_socket, AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    R("connect(backlog full nonblock)", K(SYS_connect, third, &u, ul));
    absaddr(&n, "dtnothing", &nl);
    R("connect(abstract missing)", K(SYS_connect, third, &n, nl));

    /* credentials */
    struct ucred { int pid, uid, gid; } uc = { 0, 0, 0 };
    socklen_t cl = sizeof uc;
    R("getsockopt(SO_PEERCRED)", K(SYS_getsockopt, cs, SOL_SOCKET, 17, &uc, &cl));
    NOTE("peercred pid is ours: %s uid=%d gid=%d len=%u", yn(uc.pid == K(SYS_getpid)), uc.uid, uc.gid, cl);
    cl = sizeof uc;
    R("getsockopt(SO_PEERCRED unconnected)", K(SYS_getsockopt, extra, SOL_SOCKET, 17, &uc, &cl) == 0 ? 0 : -1);
    int one = 1;
    R("setsockopt(SO_PASSCRED)", K(SYS_setsockopt, as, SOL_SOCKET, 16, &one, sizeof one));
    R("write(client)", K(SYS_write, cs, "cred", 4));
    {
        char cb[64] __attribute__((aligned(8)));
        struct iovec io = { b, sizeof b };
        struct msghdr mh = { .msg_iov = &io, .msg_iovlen = 1, .msg_control = cb, .msg_controllen = sizeof cb };
        R("recvmsg(SCM_CREDENTIALS)", K(SYS_recvmsg, as, &mh, 0));
        struct cmsghdr *c = CMSG_FIRSTHDR(&mh);
        NOTE("cmsg is credentials: %s", yn(c && c->cmsg_level == SOL_SOCKET && c->cmsg_type == 2));
        if (c) {
            struct ucred *p = (struct ucred *)CMSG_DATA(c);
            NOTE("credentials pid ours: %s uid=%d gid=%d", yn(p->pid == K(SYS_getpid)), p->uid, p->gid);
        }
    }
    /* connected datagram sockets */
    long da = K(SYS_socket, AF_UNIX, SOCK_DGRAM, 0), db = K(SYS_socket, AF_UNIX, SOCK_DGRAM, 0);
    absaddr(&u, "dtdg", &ul);
    R("bind(dgram b)", K(SYS_bind, db, &u, ul));
    R("send(unconnected dgram)", K(SYS_sendto, da, "x", 1, 0, 0, 0));
    R("connect(dgram a -> b)", K(SYS_connect, da, &u, ul));
    R("send(connected dgram)", K(SYS_sendto, da, "hi", 2, 0, 0, 0));
    nl = sizeof n;
    RF("recvfrom(dgram b)", K(SYS_recvfrom, db, b, 8, 0, &n, &nl), "\"%.2s\" from-len=%u", b, nl);
    struct sockaddr un_ = { AF_UNSPEC };
    R("connect(dgram AF_UNSPEC)", K(SYS_connect, da, &un_, sizeof(struct sockaddr)));
    R("send(after disconnect)", K(SYS_sendto, da, "x", 1, 0, 0, 0));
    R("sendto(oversized dgram)", K(SYS_sendto, da, b, 1 << 20, 0, &u, ul));
    R("close(dgram b)", K(SYS_close, db));
    R("connect(dgram a -> closed)", K(SYS_connect, da, &u, ul));
    R("sendto(dgram to closed)", K(SYS_sendto, da, "x", 1, 0, &u, ul));
    {
        long dc = K(SYS_socket, AF_UNIX, SOCK_DGRAM, 0);
        struct sockaddr_un sa;
        socklen_t sl;

        absaddr(&sa, "dtabs2", &sl);
        R("connect(stream name from dgram)", K(SYS_connect, dc, &sa, sl));
    }

    /* timeouts and nonblocking reads */
    {
        struct { long s, us; } tv = { 0, 50000 };
        R("setsockopt(SO_RCVTIMEO)", K(SYS_setsockopt, as, SOL_SOCKET, 20, &tv, sizeof tv));
        R("read(timeout)", K(SYS_read, as, b, 1));
    }
    R("shutdown(unconnected stream)", K(SYS_shutdown, K(SYS_socket, AF_UNIX, SOCK_STREAM, 0), 2));
    R("close(cs)", K(SYS_close, cs));
    R("read(after client close)", K(SYS_read, as, b, 8));
    R("read(eof)", K(SYS_read, as, b, 8));
    R("write(to closed peer)", ({ ignsig(SIGPIPE); K(SYS_write, as, "x", 1); }));
    return 0;
}
