/* The interface ioctls for loopback, and the format of /proc/stat. A machine's other interfaces are not compared. */
#include "trace.h"
#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

static void conf(const char *label, long s, char *buf, int len) {
    struct ifconf c = { .ifc_len = len, .ifc_buf = buf };
    long r = K(SYS_ioctl, s, SIOCGIFCONF, &c);
    if (r || !buf) { tr(label, r, "whole entries=%s", yn(c.ifc_len >= 40 && c.ifc_len % 40 == 0)); return; }
    const char *found = "no";
    for (int i = 0; i + (int)sizeof(struct ifreq) <= c.ifc_len; i += sizeof(struct ifreq)) {
        struct ifreq *q = (void *)(buf + i);
        struct sockaddr_in *a = (void *)&q->ifr_addr;
        if (!strcmp(q->ifr_name, "lo")) found = a->sin_family == AF_INET && a->sin_addr.s_addr == htonl(0x7f000001) ? "yes" : "wrong address";
    }
    tr(label, r, "lo=%s whole entries=%s", found, yn(c.ifc_len % 40 == 0));
}

int main(void) {
    init();
    char buf[40 * 32];
    for (int k = 0; k < 2; k++) {
        long s = K(SYS_socket, k ? AF_UNIX : AF_INET, SOCK_DGRAM, 0);
        NOTE("%s socket", k ? "unix" : "inet");
        conf("ioctl(SIOCGIFCONF, size only)", s, 0, 0);
        conf("ioctl(SIOCGIFCONF)", s, buf, sizeof buf);
        conf("ioctl(SIOCGIFCONF, no room)", s, buf, 39);
        conf("ioctl(SIOCGIFCONF, bad buffer)", s, (void *)8, 400);
        R("ioctl(SIOCGIFCONF, bad address)", K(SYS_ioctl, s, SIOCGIFCONF, 8));
        struct ifreq q;
        memset(&q, 0, sizeof q);
        strcpy(q.ifr_name, "lo");
        RF("ioctl(SIOCGIFINDEX lo)", K(SYS_ioctl, s, SIOCGIFINDEX, &q), "%d", q.ifr_ifindex);
        memset(q.ifr_name, 'x', sizeof q.ifr_name);
        RF("ioctl(SIOCGIFNAME 1)", K(SYS_ioctl, s, SIOCGIFNAME, &q), "%s", q.ifr_name);
        q.ifr_ifindex = 4711;
        R("ioctl(SIOCGIFNAME, no such index)", K(SYS_ioctl, s, SIOCGIFNAME, &q));
        q.ifr_ifindex = 0;
        R("ioctl(SIOCGIFNAME 0)", K(SYS_ioctl, s, SIOCGIFNAME, &q));
        strcpy(q.ifr_name, "none0");
        R("ioctl(SIOCGIFINDEX, no such name)", K(SYS_ioctl, s, SIOCGIFINDEX, &q));
        R("ioctl(TCGETS)", K(SYS_ioctl, s, 0x5401, &q));
        K(SYS_close, s);
    }

    static char t[1 << 16];
    unsigned long v[10], total[2], idle[2];
    for (int k = 0; k < 2; k++) {
        long f = K(SYS_open, "/proc/stat", O_RDONLY, 0), n = 0, r;
        while ((r = K(SYS_read, f, t + n, sizeof t - 1 - n)) > 0) n += r;
        t[n] = 0;
        K(SYS_close, f);
        int got = sscanf(t, "cpu  %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu\n", v, v + 1, v + 2, v + 3, v + 4, v + 5, v + 6, v + 7, v + 8, v + 9);
        if (!k) NOTE("cpu line has %d numbers", got);
        total[k] = 0;
        for (int i = 0; i < got; i++) total[k] += v[i];
        idle[k] = v[3];
        if (!k) for (unsigned long x = 0, until = 40000000ul; x < until; x++) __asm__ volatile("");
        if (!k) { struct timespec ts = { 0, 50000000 }; K(SYS_nanosleep, &ts, 0); }
    }
    NOTE("time went on: %s, some of it idle: %s", yn(total[1] > total[0]), yn(idle[1] >= idle[0]));
    int cpus = 0;
    for (char *l = t; (l = strstr(l, "\ncpu")); l++) cpus++;
    NOTE("a line per CPU: %s", yn(cpus >= 1 && strstr(t, "\ncpu0 ") != 0));
    static const char *const keys[] = { "\nintr ", "\nctxt ", "\nbtime ", "\nprocesses ", "\nprocs_running ", "\nprocs_blocked ", "\nsoftirq " };
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) NOTE("has %s: %s", keys[i] + 1, yn(strstr(t, keys[i]) != 0));
    char *b = strstr(t, "\nbtime ");
    struct timespec now, up;
    K(SYS_clock_gettime, CLOCK_REALTIME, &now); K(SYS_clock_gettime, CLOCK_BOOTTIME, &up);
    long d = b ? (now.tv_sec - up.tv_sec) - atol(b + 7) : 99;
    NOTE("btime is the time of the boot: %s", yn(d >= -2 && d <= 2));
    return 0;
}
