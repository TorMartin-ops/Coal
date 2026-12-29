/* What clients that wait in the queue of a listener hear when it goes. */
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

int main(void) {
    init();
    listener_goes();
    return 0;
}
