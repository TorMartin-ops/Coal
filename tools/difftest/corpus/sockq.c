/* Sockets with something waiting: how many connections a backlog holds, what clients hear when the listener goes, reads of nothing,
 * datagrams behind an error, and port 0. */
#include "trace.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/time.h>

#define MANY 100
static char b[70000];

static struct sockaddr_in loop(int port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = (unsigned short)port };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
static long bound(int type, struct sockaddr_in *a) {
    unsigned l = sizeof *a;
    long s = K(SYS_socket, AF_INET, type, 0);
    *a = loop(0);
    K(SYS_bind, s, a, sizeof *a);
    K(SYS_getsockname, s, a, &l);
    return s;
}
static void ms(int n) { struct timespec t = { 0, n * 1000000L }; K(SYS_nanosleep, &t, 0); }

static void backlog(int n, int tries) {
    struct sockaddr_in a;
    struct timeval wait = { 0, 200000 };
    long s = bound(SOCK_STREAM, &a), c[16];
    int ok = 0;
    R("listen", K(SYS_listen, s, n));
    for (int i = 0; i < tries; i++) {
        c[i] = K(SYS_socket, AF_INET, SOCK_STREAM, 0);
        K(SYS_setsockopt, c[i], SOL_SOCKET, SO_SNDTIMEO, &wait, sizeof wait);
        ok += K(SYS_connect, c[i], &a, sizeof a) == 0;
    }
    NOTE("listen(%d) holds %d of %d", n, ok, tries);
    for (int i = 0; i < tries; i++) K(SYS_close, c[i]);
    K(SYS_close, s);
}

static void listener_goes(void) {
    static long c[MANY];
    struct sockaddr_in a;
    long s = bound(SOCK_STREAM, &a);
    int up = 0, reset = 0, silent = 0;
    K(SYS_listen, s, 1000);
    for (int i = 0; i < MANY; i++) up += K(SYS_connect, c[i] = K(SYS_socket, AF_INET, SOCK_STREAM, 0), &a, sizeof a) == 0;
    R("close(listener)", K(SYS_close, s));
    for (int i = 0; i < MANY; i++) {
        struct pollfd p = { (int)c[i], POLLIN, 0 };
        if (K(SYS_poll, &p, 1, 100) != 1) silent++;
        else reset += K(SYS_read, c[i], b, 1) == -ECONNRESET;
        K(SYS_close, c[i]);
    }
    NOTE("of %d connections that waited %d were up, %d reset, %d never told", MANY, up, reset, silent);
}

/* A read that waits although it must not ends after a while. */
static void limit(long s) { struct timeval t = { 0, 200000 }; K(SYS_setsockopt, s, SOL_SOCKET, SO_RCVTIMEO, &t, sizeof t); }

static void nothing(void) {
    struct sockaddr_in a;
    long s = bound(SOCK_STREAM, &a), c = K(SYS_socket, AF_INET, SOCK_STREAM, 0);
    struct msghdr m = { 0 };
    struct iovec v[2] = { { b, 0 }, { b, 8 } };
    int sv[2];
    K(SYS_listen, s, 5);
    limit(c); limit(s);
    R("read(0 bytes, not connected)", K(SYS_read, c, b, 0));
    R("read(0 bytes, listener)", K(SYS_read, s, b, 0));
    K(SYS_connect, c, &a, sizeof a);
    long p = K(SYS_accept, s, 0, 0);
    R("read(0 bytes, no data)", K(SYS_read, c, b, 0));
    R("readv(0 bytes, no data)", K(SYS_readv, c, v, 1));
    R("recvfrom(0 bytes, no data)", K(SYS_recvfrom, c, b, 0, MSG_DONTWAIT, 0, 0));
    R("recvmsg(0 bytes, no data)", K(SYS_recvmsg, c, &m, MSG_DONTWAIT));
    K(SYS_write, p, "abc", 3);
    R("read(0 bytes, data)", K(SYS_read, c, b, 0));
    R("recvmsg(0 bytes, data)", K(SYS_recvmsg, c, &m, 0));
    R("readv(0 and 8 bytes)", K(SYS_readv, c, v, 2));
    K(SYS_close, p);
    R("read(0 bytes, end of file)", K(SYS_read, c, b, 0));
    K(SYS_close, c); K(SYS_close, s);
    s = bound(SOCK_DGRAM, &a);
    c = K(SYS_socket, AF_INET, SOCK_DGRAM, 0);
    limit(s);
    R("read(0 bytes, UDP, none)", K(SYS_read, s, b, 0));
    K(SYS_sendto, c, "hi", 2, 0, &a, sizeof a);
    R("read(0 bytes, UDP)", K(SYS_read, s, b, 0));
    R("recvfrom(the datagram is still there)", K(SYS_recvfrom, s, b, 9, MSG_DONTWAIT, 0, 0));
    K(SYS_close, c); K(SYS_close, s);
    K(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv);
    limit(sv[0]);
    R("read(0 bytes, unix, none)", K(SYS_read, sv[0], b, 0));
    K(SYS_write, sv[1], "hi", 2);
    R("read(0 bytes, unix)", K(SYS_read, sv[0], b, 0));
    R("recvfrom(still there, unix)", K(SYS_recvfrom, sv[0], b, 9, MSG_DONTWAIT, 0, 0));
    K(SYS_close, sv[0]); K(SYS_close, sv[1]);
}

struct mm { struct msghdr h; unsigned len, pad; };

static void errors(void) {
    struct sockaddr_in a, c;
    struct iovec v[2] = { { b, 8 }, { b + 8, 8 } }, bad = { (void *)8, 8 };
    struct mm m[2] = { { { 0 }, 0, 0 } };
    int val; unsigned l = sizeof val;
    for (int i = 0; i < 2; i++) { m[i].h.msg_iov = &v[i]; m[i].h.msg_iovlen = 1; }

    /* one datagram waits, then the peer is gone */
    long s = bound(SOCK_DGRAM, &a), t = bound(SOCK_DGRAM, &c);
    K(SYS_connect, s, &c, sizeof c);
    K(SYS_sendto, t, "hi", 2, 0, &a, sizeof a);
    K(SYS_close, t);
    R("write(closed port)", K(SYS_write, s, "x", 1));
    ms(5);
    R("recvmmsg(datagram and error)", K(SYS_recvmmsg, s, m, 2, MSG_DONTWAIT, 0));
    R("recvmmsg(after it)", K(SYS_recvmmsg, s, m, 2, MSG_DONTWAIT, 0));
    R("recvmmsg(empty)", K(SYS_recvmmsg, s, m, 2, MSG_DONTWAIT, 0));

    /* an error after the first message belongs to the next call */
    long u = bound(SOCK_DGRAM, &c);
    K(SYS_connect, s, &c, sizeof c);
    for (int i = 0; i < 3; i++) K(SYS_sendto, u, "abc", i + 1, 0, &a, sizeof a);
    m[1].h.msg_iov = &bad;
    R("recvmmsg(second address bad)", K(SYS_recvmmsg, s, m, 2, MSG_DONTWAIT, 0));
    R("recvfrom(reports it)", K(SYS_recvfrom, s, b, 9, MSG_DONTWAIT, 0, 0));
    R("recvfrom(the third)", K(SYS_recvfrom, s, b, 9, MSG_DONTWAIT, 0, 0));
    K(SYS_sendto, u, "abc", 3, 0, &a, sizeof a);
    R("recvmmsg(one, then none)", ({ m[1].h.msg_iov = &v[1]; K(SYS_recvmmsg, s, m, 2, MSG_DONTWAIT, 0); }));
    RF("getsockopt(SO_ERROR)", K(SYS_getsockopt, s, SOL_SOCKET, SO_ERROR, &val, &l), "%d", val);

    /* a name of length 0 is no name; port 0 is nobody's */
    struct sockaddr_in zero = loop(0);
    struct msghdr h = { .msg_name = &zero, .msg_iov = &v[0], .msg_iovlen = 1 };
    long none = K(SYS_socket, AF_INET, SOCK_DGRAM, 0), other = K(SYS_socket, AF_INET, SOCK_DGRAM, 0);
    R("sendmsg(name of length 0)", K(SYS_sendmsg, s, &h, 0));
    R("recvfrom(it arrived)", K(SYS_recvfrom, u, b, 9, MSG_DONTWAIT, 0, 0));
    R("sendmsg(name of length 0, not connected)", K(SYS_sendmsg, none, &h, 0));
    R("sendto(address of length 0)", K(SYS_sendto, s, b, 1, 0, &c, 0));
    R("sendto(port 0)", K(SYS_sendto, other, b, 1, 0, &zero, sizeof zero));
    R("sendto(port 0, too long)", K(SYS_sendto, other, b, 70000, 0, &zero, sizeof zero));
    R("connect(port 0)", K(SYS_connect, other, &zero, sizeof zero));
    R("write(port 0)", K(SYS_write, other, b, 1));
    ms(5);
    R("recvfrom(a socket without a port)", K(SYS_recvfrom, none, b, 9, MSG_DONTWAIT, 0, 0));
    R("recvfrom(the sender)", K(SYS_recvfrom, other, b, 9, MSG_DONTWAIT, 0, 0));
}

int main(void) {
    init();
    backlog(0, 3); backlog(1, 4); backlog(5, 8); backlog(-1, 12);
    listener_goes();
    nothing();
    errors();
    return 0;
}
