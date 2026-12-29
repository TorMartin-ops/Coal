/* Who may use which extended attributes: trusted.* and writing security.* need CAP_SYS_ADMIN, not uid 0; user.* follows the mode. */
#include "trace.h"
#include <sys/wait.h>

#define F "/dev/shm/dt_xattr"
#define CHILD(...) do { long c_ = K(SYS_fork); if (!c_) { __VA_ARGS__; K(SYS_exit, 0); } int s_; K(SYS_wait4, c_, &s_, 0, 0); } while (0)

static void drop(void) {
    struct { unsigned version; int pid; } h = { 0x20080522u, 0 };
    unsigned d[6] = { 0 };
    R("capset(none)", K(SYS_capset, &h, d));
}

static void list(const char *label) {
    char b[256];
    long n = K(SYS_listxattr, F, b, sizeof b);
    int trusted = 0, security = 0, user = 0;
    for (long i = 0; i < n; i += (long)strlen(b + i) + 1) {      /* the host may add attributes of its own */
        trusted += !strcmp(b + i, "trusted.a");
        security += !strcmp(b + i, "security.dt_a");
        user += !strcmp(b + i, "user.a");
    }
    tr(label, n < 0 ? n : 0, "trusted=%d security=%d user=%d", trusted, security, user);
}

static void each(void) {
    static const char *const names[] = { "trusted.a", "security.dt_a", "user.a" };
    char b[16], label[80];
    for (int i = 0; i < 3; i++) {
#define L(call) (snprintf(label, sizeof label, "%s(%s)", call, names[i]), label)
        R(L("getxattr"), K(SYS_getxattr, F, names[i], b, sizeof b));
        R(L("setxattr"), K(SYS_setxattr, F, names[i], "22", 2, 0));
        R(L("removexattr"), K(SYS_removexattr, F, names[i]));
    }
    list("listxattr");
}

static void fill(void) {
    K(SYS_unlink, F);
    K(SYS_close, K(SYS_open, F, O_CREAT | O_RDWR, 0644));
    R("setxattr(trusted.a, root)", K(SYS_setxattr, F, "trusted.a", "1", 1, 0));
    R("setxattr(security.dt_a, root)", K(SYS_setxattr, F, "security.dt_a", "1", 1, 0));
    R("setxattr(user.a, root)", K(SYS_setxattr, F, "user.a", "1", 1, 0));
}

int main(void) {
    init();
    fill();
    list("listxattr(root)");
    CHILD(NOTE("root without capabilities"); drop(); each());
    fill();
    CHILD(NOTE("uid 1000"); K(SYS_setresuid, 1000, 1000, 1000); each());
    NOTE("root");
    each();
    K(SYS_unlink, F);
    return 0;
}
