/* Hundreds of TCP connections at once over loopback: made, all used, all closed, and made again while the first ones are in TIME_WAIT. */
#include "trace.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/resource.h>
#define N 300

static int c[N], s[N];

static void round_(int ls, struct sockaddr_in *a, int k) {
    int ok = 0, err = 0;
    for (int i = 0; i < N; i++) {                   /* none is accepted before all have connected: the backlog holds them */
        c[i] = (int)K(SYS_socket, AF_INET, SOCK_STREAM, 0);
        long r = c[i] < 0 ? c[i] : K(SYS_connect, c[i], a, sizeof *a);
        if (r) { if (!err) err = (int)r; } else ok++;
    }
    tr("connect(300 at once)", err ? err : 0, "round %d: %d", k, ok);
    if (err) return;
    ok = 0;
    for (int i = 0; i < N; i++) ok += (s[i] = (int)K(SYS_accept, ls, 0, 0)) >= 0;
    NOTE("accepted %d", ok);
    ok = 0;
    for (int i = 0; i < N; i++) ok += K(SYS_write, c[i], &i, sizeof i) == sizeof i;
    NOTE("wrote on %d", ok);
    static char used[N];
    memset(used, 0, sizeof used);
    ok = 0;
    for (int i = 0; i < N; i++) {                   /* each arrives on a socket of its own, and goes back */
        int v = -1;
        if (K(SYS_read, s[i], &v, sizeof v) == sizeof v && v >= 0 && v < N && !used[v]) { used[v] = 1; ok++; }
        v += 1000;
        K(SYS_write, s[i], &v, sizeof v);
    }
    NOTE("read %d different ones", ok);
    ok = 0;
    for (int i = 0; i < N; i++) { int v = -1; ok += K(SYS_read, c[i], &v, sizeof v) == sizeof v && v == i + 1000; }
    NOTE("answered to the right one %d", ok);
    for (int i = 0; i < N; i++) K(SYS_close, i % 2 ? c[i] : s[i]);
    ok = 0;
    for (int i = 0; i < N; i++) { int v; ok += K(SYS_read, i % 2 ? s[i] : c[i], &v, 1) == 0; }
    NOTE("end of file on %d", ok);
    for (int i = 0; i < N; i++) K(SYS_close, i % 2 ? s[i] : c[i]);
}

int main(void) {
    init();
    ignsig(SIGPIPE);
    struct rlimit rl = { 1024, 1024 };
    K(SYS_setrlimit, RLIMIT_NOFILE, &rl);
    int ls = (int)K(SYS_socket, AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in a = { .sin_family = AF_INET };
    unsigned l = sizeof a;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    R("bind", K(SYS_bind, ls, &a, sizeof a));
    R("listen(1000)", K(SYS_listen, ls, 1000));
    K(SYS_getsockname, ls, &a, &l);
    for (int k = 1; k <= 3; k++) round_(ls, &a, k);
    return 0;
}
