/* Datagrams with several buffers, sendmmsg and recvmmsg, ICMP errors with IP_RECVERR, connected UDP sockets. Loopback only. */
#include "trace.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>

/* linux/errqueue.h, which musl-gcc does not find */
struct sock_extended_err { uint32_t ee_errno; uint8_t ee_origin, ee_type, ee_code, ee_pad; uint32_t ee_info, ee_data; };
#define SO_EE_OFFENDER(e) ((void *)((e) + 1))

static struct sockaddr_in loop(unsigned port) {
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((unsigned short)port) };
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    return a;
}
static unsigned portof(long fd) {
    struct sockaddr_in a; unsigned l = sizeof a;
    return K(SYS_getsockname, fd, &a, &l) == 0 ? ntohs(a.sin_port) : 0;
}
static long udp(unsigned *port) {
    long fd = K(SYS_socket, AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in a = loop(0);
    if (port) { K(SYS_bind, fd, &a, sizeof a); *port = portof(fd); }
    return fd;
}
/* the kernel's struct msghdr: musl's has padding members */
struct kmsg { void *msg_name; unsigned msg_namelen; struct iovec *msg_iov; size_t msg_iovlen; void *msg_control; size_t msg_controllen; unsigned msg_flags; };
struct kcmsg { size_t cmsg_len; int cmsg_level, cmsg_type; };
struct mm { struct kmsg h; unsigned len; };
static struct iovec iov_(void *b, size_t n) { return (struct iovec){ b, n }; }
#define ERRQ(label, fd, n) errq(label, fd, n, 256)
/* One entry of the error queue: payload, original destination and the ICMP error. */
static void errq(const char *label, long fd, size_t n, size_t ctl) {
    char b[64] = {0}; _Alignas(8) char c[256] = {0};
    struct sockaddr_in to = {0};
    struct iovec v = iov_(b, n);
    struct kmsg m = { &to, sizeof to, &v, 1, c, ctl, 0 };
    long r = K(SYS_recvmsg, fd, &m, MSG_ERRQUEUE);
    if (r < 0) { tr(label, r, NULL); return; }
    struct kcmsg *h = m.msg_controllen >= sizeof *h ? (void *)c : NULL;
    if (!h || h->cmsg_len < sizeof *h + sizeof(struct sock_extended_err)) {
        tr(label, r, "\"%.10s\" flags=%x ctl=%zu", b, m.msg_flags, m.msg_controllen);
        return;
    }
    struct sock_extended_err *e = (void *)(h + 1);
    struct sockaddr_in *o = (void *)SO_EE_OFFENDER(e);
    tr(label, r, "\"%.10s\" flags=%x ctl=%zu level=%d type=%d %s origin=%d icmp=%d/%d info=%u offender=%d/%s to=%s namelen=%u", b, m.msg_flags,
       m.msg_controllen, h->cmsg_level, h->cmsg_type, errname(e->ee_errno), e->ee_origin, e->ee_type, e->ee_code, e->ee_info, o->sin_family,
       yn(o->sin_addr.s_addr == htonl(INADDR_LOOPBACK)), yn(to.sin_addr.s_addr == htonl(INADDR_LOOPBACK) && to.sin_port), m.msg_namelen);
}
static void ready(const char *label, long fd) {
    struct pollfd p = { (int)fd, POLLIN, 0 };
    long r = K(SYS_poll, &p, 1, 0);
    tr(label, r, "revents=%x", p.revents);
}

int main(void) {
    init();
    ignsig(SIGPIPE);
    unsigned port, closed;
    long s = udp(&port), c = udp(NULL);
    struct sockaddr_in to = loop(port), from;
    unsigned fl;

    /* scatter and gather */
    struct iovec v[40];
    v[0] = iov_("abc", 3); v[1] = iov_("", 0); v[2] = iov_("defgh", 5);
    struct kmsg m = { &to, sizeof to, v, 3, 0, 0, 0 };
    R("sendmsg(3 buffers)", K(SYS_sendmsg, c, &m, 0));
    char x[4] = {0}, y[16] = {0}, big[256] = {0};
    v[0] = iov_(x, 2); v[1] = iov_(y, 16);
    m = (struct kmsg){ &from, sizeof from, v, 2, big, 64, 0x55 };
    RF("recvmsg(2 buffers)", K(SYS_recvmsg, s, &m, 0), "\"%.2s\" \"%s\" flags=%x ctl=%zu namelen=%u", x, y, m.msg_flags, m.msg_controllen, m.msg_namelen);
    K(SYS_sendto, c, "0123456789", 10, 0, &to, sizeof to);
    K(SYS_sendto, c, "0123456789", 10, 0, &to, sizeof to);
    K(SYS_sendto, c, "0123456789", 10, 0, &to, sizeof to);
    memset(y, 0, sizeof y); v[1] = iov_(y, 3);
    m = (struct kmsg){ 0, 0, v, 2, 0, 0, 0 };
    RF("recvmsg(too short)", K(SYS_recvmsg, s, &m, 0), "\"%.2s\" \"%s\" flags=%x", x, y, m.msg_flags);
    RF("recvmsg(too short, MSG_TRUNC)", K(SYS_recvmsg, s, &m, MSG_TRUNC), "flags=%x", m.msg_flags);
    RF("recvfrom(MSG_TRUNC)", K(SYS_recvfrom, s, y, 4, MSG_TRUNC, 0, 0), "\"%.4s\"", y);
    for (int i = 0; i < 40; i++) v[i] = iov_("0123456789" + i % 10, 1);
    m = (struct kmsg){ &to, sizeof to, v, 40, 0, 0, 0 };
    R("sendmsg(40 buffers)", K(SYS_sendmsg, c, &m, 0));
    RF("recvfrom(40 buffers)", K(SYS_recvfrom, s, big, sizeof big, 0, 0, 0), "\"%.40s\"", big);
    m.msg_iovlen = 1025;
    R("sendmsg(1025 buffers)", K(SYS_sendmsg, c, &m, 0));
    m.msg_iovlen = 1; v[0] = iov_((void *)8, 5);
    R("sendmsg(bad buffer)", K(SYS_sendmsg, c, &m, 0));
    v[0].iov_len = (size_t)-1;
    R("sendmsg(negative length)", K(SYS_sendmsg, c, &m, 0));
    m.msg_iovlen = 0;
    R("sendmsg(no buffers)", K(SYS_sendmsg, c, &m, 0));
    R("recvfrom(empty datagram)", K(SYS_recvfrom, s, big, sizeof big, MSG_DONTWAIT, 0, 0));
    R("recvmsg(empty queue)", ({ v[0] = iov_(x, 2); m.msg_iovlen = 1; K(SYS_recvmsg, s, &m, MSG_DONTWAIT); }));

    /* sendmmsg and recvmmsg */
    struct mm out[5], in[5];
    struct iovec ov[5], iv[5];
    char ib[5][8];
    memset(out, 0, sizeof out);
    for (int i = 0; i < 5; i++) { ov[i] = iov_("message" + i, (size_t)(7 - i)); out[i].h = (struct kmsg){ &to, sizeof to, &ov[i], 1, 0, 0, 0 }; }
#define IN() do { memset(ib, 0, sizeof ib); memset(in, 0, sizeof in); \
        for (int i = 0; i < 5; i++) { iv[i] = iov_(ib[i], 7); in[i].h = (struct kmsg){ 0, 0, &iv[i], 1, 0, 0, 0 }; } } while (0)
#define SHOW "%u:%.7s %u:%.7s %u:%.7s", in[0].len, ib[0], in[1].len, ib[1], in[2].len, ib[2]
    IN();
    RF("sendmmsg(3)", K(SYS_sendmmsg, c, out, 3, 0), "len=%u,%u,%u,%u", out[0].len, out[1].len, out[2].len, out[3].len);
    RF("recvmmsg(5, DONTWAIT)", K(SYS_recvmmsg, s, in, 5, MSG_DONTWAIT, 0), SHOW);
    IN();
    R("recvmmsg(nothing there)", K(SYS_recvmmsg, s, in, 5, MSG_DONTWAIT, 0));
    K(SYS_sendmmsg, c, out, 2, 0);
    RF("recvmmsg(WAITFORONE)", K(SYS_recvmmsg, s, in, 5, MSG_WAITFORONE, 0), SHOW);
    K(SYS_sendmmsg, c, out, 3, 0);
    struct timespec t = { 0, 0 };
    IN();
    RF("recvmmsg(zero timeout)", K(SYS_recvmmsg, s, in, 5, 0, &t), SHOW);
    t.tv_sec = 100;
    RF("recvmmsg(100 s, 2 wanted)", K(SYS_recvmmsg, s, in, 2, 0, &t), "time left=%s", yn(t.tv_sec == 99));
    t = (struct timespec){ 0, 1000000000 };
    R("recvmmsg(bad timeout)", K(SYS_recvmmsg, s, in, 2, MSG_DONTWAIT, &t));
    t = (struct timespec){ -1, 0 };
    R("recvmmsg(negative timeout)", K(SYS_recvmmsg, s, in, 2, MSG_DONTWAIT, &t));
    R("recvmmsg(timeout address)", K(SYS_recvmmsg, s, in, 2, MSG_DONTWAIT, 8));
    out[1].h.msg_iov = (void *)8;
    R("sendmmsg(second one bad)", K(SYS_sendmmsg, c, out, 3, 0));
    R("sendmmsg(first one bad)", K(SYS_sendmmsg, c, out + 1, 2, 0));
    R("sendmmsg(none)", K(SYS_sendmmsg, c, out, 0, 0));
    R("sendmmsg(bad address)", K(SYS_sendmmsg, c, 8, 1, 0));
    R("sendmmsg(bad descriptor)", K(SYS_sendmmsg, 99, out, 1, 0));
    R("sendmmsg(not a socket)", ({ long f = K(SYS_open, "/", O_RDONLY, 0); long r = K(SYS_sendmmsg, f, out, 1, 0); K(SYS_close, f); r; }));
    R("recvmmsg(bad descriptor)", K(SYS_recvmmsg, 99, in, 1, 0, 0));
    IN();
    RF("recvmmsg(the good one)", K(SYS_recvmmsg, s, in, 5, MSG_DONTWAIT, 0), SHOW);
    int sv[2];
    K(SYS_socketpair, AF_UNIX, SOCK_DGRAM, 0, sv);
    for (int i = 0; i < 5; i++) out[i].h = (struct kmsg){ 0, 0, &ov[i], 1, 0, 0, 0 };
    IN();
    R("sendmmsg(unix)", K(SYS_sendmmsg, sv[0], out, 3, 0));
    RF("recvmmsg(unix)", K(SYS_recvmmsg, sv[1], in, 5, MSG_DONTWAIT, 0), SHOW);

    /* a port nobody listens on */
    long gone = udp(&closed);
    K(SYS_close, gone);
    struct sockaddr_in nobody = loop(closed);
    int one = 1, val = 7; unsigned vl = sizeof val;
    R("sendto(closed port)", K(SYS_sendto, c, "lost", 4, 0, &nobody, sizeof nobody));
    ready("poll(no IP_RECVERR)", c);
    R("sendto(after it)", K(SYS_sendto, c, "ok", 2, 0, &to, sizeof to));
    RF("getsockopt(IP_RECVERR)", K(SYS_getsockopt, c, SOL_IP, IP_RECVERR, &val, &vl), "%d len=%u", val, vl);
    R("setsockopt(IP_RECVERR)", K(SYS_setsockopt, c, SOL_IP, IP_RECVERR, &one, sizeof one));
    RF("getsockopt(IP_RECVERR)", K(SYS_getsockopt, c, SOL_IP, IP_RECVERR, &val, &vl), "%d len=%u", val, vl);
    vl = 1; val = 0;
    RF("getsockopt(IP_RECVERR, 1 byte)", K(SYS_getsockopt, c, SOL_IP, IP_RECVERR, &val, &vl), "%d len=%u", val, vl);
    ERRQ("recvmsg(ERRQUEUE, empty)", c, 64);
    K(SYS_sendto, c, "first", 5, 0, &nobody, sizeof nobody);
    ready("poll(error queued)", c);
    R("sendto(reports it)", K(SYS_sendto, c, "x", 1, 0, &to, sizeof to));
    ready("poll(still queued)", c);
    ERRQ("recvmsg(ERRQUEUE)", c, 64);
    ERRQ("recvmsg(ERRQUEUE, taken)", c, 64);
    ready("poll(taken)", c);
    K(SYS_sendto, c, "second one", 10, 0, &nobody, sizeof nobody);
    errq("recvmsg(ERRQUEUE, short)", c, 3, 256);
    R("sendto(reading the queue cleared it)", K(SYS_sendto, c, "y", 1, 0, &to, sizeof to));
    K(SYS_sendto, c, "third", 5, 0, &nobody, sizeof nobody);
    errq("recvmsg(ERRQUEUE, no control)", c, 64, 0);
    K(SYS_sendto, c, "fourth", 6, 0, &nobody, sizeof nobody);
    memset(big, 0, sizeof big);
    RF("recvfrom(ERRQUEUE)", K(SYS_recvfrom, c, big, 64, MSG_ERRQUEUE, 0, 0), "\"%s\"", big);
    K(SYS_sendto, c, "fifth", 5, 0, &nobody, sizeof nobody);
    R("setsockopt(IP_RECVERR off)", K(SYS_setsockopt, c, SOL_IP, IP_RECVERR, &(int){0}, sizeof one));
    ERRQ("recvmsg(ERRQUEUE, purged)", c, 64);
    R("getsockopt(SO_ERROR)", K(SYS_getsockopt, c, SOL_SOCKET, SO_ERROR, &val, &(unsigned){4}));
    long st = K(SYS_socket, AF_INET, SOCK_STREAM, 0);
    R("setsockopt(IP_RECVERR, TCP)", K(SYS_setsockopt, st, SOL_IP, IP_RECVERR, &one, sizeof one));
    ERRQ("recvmsg(ERRQUEUE, TCP)", st, 8);

    /* connected sockets */
    while (K(SYS_recvfrom, s, big, sizeof big, MSG_DONTWAIT, 0, 0) >= 0) { }
    unsigned p1, p2;
    long a = udp(&p1), b = udp(&p2);
    struct sockaddr_in aa = loop(p1), ab = loop(p2);
    R("connect(udp)", K(SYS_connect, a, &ab, sizeof ab));
    K(SYS_sendto, s, "stranger", 8, 0, &aa, sizeof aa);
    K(SYS_sendto, b, "peer", 4, 0, &aa, sizeof aa);
    memset(big, 0, sizeof big);
    RF("recvfrom(connected)", K(SYS_recvfrom, a, big, 32, MSG_DONTWAIT, 0, 0), "\"%s\"", big);
    R("recvfrom(connected, no more)", K(SYS_recvfrom, a, big, 32, MSG_DONTWAIT, 0, 0));
    struct sockaddr_in un = { .sin_family = AF_UNSPEC };
    R("connect(AF_UNSPEC)", K(SYS_connect, a, &un, sizeof un));
    fl = sizeof from;
    R("getpeername(after it)", K(SYS_getpeername, a, &from, &fl));
    NOTE("the bound port stays: %s", yn(portof(a) == p1));
    R("write(after it)", K(SYS_write, a, "x", 1));
    K(SYS_sendto, s, "stranger", 8, 0, &aa, sizeof aa);
    R("recvfrom(anyone again)", K(SYS_recvfrom, a, big, 32, MSG_DONTWAIT, 0, 0));
    long d = udp(NULL);
    K(SYS_connect, d, &to, sizeof to);
    NOTE("connect picked a port: %s", yn(portof(d) != 0));
    K(SYS_connect, d, &un, sizeof un);
    NOTE("which AF_UNSPEC gives up: %s", yn(portof(d) == 0));
    return 0;
}
