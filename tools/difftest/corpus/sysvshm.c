/* System V shared memory: get, attach, detach, control, permissions, and what fork, execve and exit do to an attachment. */
#include "trace.h"
#include <sys/ipc.h>
#include <sys/wait.h>

struct ds { int key; unsigned uid, gid, cuid, cgid, mode; unsigned short seq, pad; unsigned long u1, u2, size; long atime, dtime, ctime; int cpid, lpid; unsigned long nattch, u4, u5; };
enum { RMID, SET, STAT, INFO, LOCK = 11, UNLOCK, SHM_STAT_ = 13, SHM_INFO_ };
#define RDONLY 010000
#define RND 020000
#define REMAP 040000
#define BAD(p) ((long)(p) < 0 && (long)(p) >= -4095)

static int id;
static void stat_(const char *label, int i) {
    struct ds d;
    memset(&d, 0x5a, sizeof d);
    long r = K(SYS_shmctl, i, STAT, &d);
    if (r) { tr(label, r, NULL); return; }
    tr(label, r, "size=%lu mode=%o key=%s owner=%u:%u creator=%u:%u nattch=%lu attached=%s detached=%s last=%s creator is %s", d.size, d.mode, d.key ? "set" : "0",
       d.uid, d.gid, d.cuid, d.cgid, d.nattch, yn(d.atime != 0), yn(d.dtime != 0), d.lpid == K(SYS_getpid) ? "me" : d.lpid ? "other" : "nobody", d.cpid == K(SYS_getpid) ? "me" : "other");
}
static unsigned long nattch(int i) { struct ds d; return K(SYS_shmctl, i, STAT, &d) ? 999 : d.nattch; }
static long at(int i, void *a, int f) { return K(SYS_shmat, i, a, f); }
#define AT(label, i, a, f) ({ long p_ = at(i, a, f); tr(label, BAD(p_) ? p_ : 0, "page aligned=%s", yn(!(p_ & 4095))); p_; })
#define CHILD(...) do { long c_ = K(SYS_fork); if (!c_) { __VA_ARGS__; K(SYS_exit, 0); } int s_; K(SYS_wait4, c_, &s_, 0, 0); if (s_ & 0x7f) NOTE("child killed by signal %d", s_ & 0x7f); } while (0)

int main(int argc, char **argv) {
    init();
    if (argc > 1) { NOTE("after execve nattch=%lu", nattch(atoi(argv[1]))); return 0; }
    int key = 0x434f0000 | ((int)K(SYS_getpid) & 0xffff);

    R("shmget(no such key)", K(SYS_shmget, key, 100, 0));
    R("shmget(size 0)", K(SYS_shmget, key, 0, IPC_CREAT | 0600));
    long i = K(SYS_shmget, key, 5000, IPC_CREAT | IPC_EXCL | 0640);
    id = (int)i;
    tr("shmget(create)", i < 0 ? i : 0, NULL);
    stat_("shmctl(STAT, new)", id);
    NOTE("same id by key: %s", yn(K(SYS_shmget, key, 0, 0) == i));
    NOTE("same id with CREAT: %s", yn(K(SYS_shmget, key, 5000, IPC_CREAT | 0600) == i));
    R("shmget(EXCL)", K(SYS_shmget, key, 5000, IPC_CREAT | IPC_EXCL | 0600));
    R("shmget(larger)", K(SYS_shmget, key, 5001, 0));
    long p1 = K(SYS_shmget, IPC_PRIVATE, 10, 0600), p2 = K(SYS_shmget, IPC_PRIVATE, 10, 0600);
    NOTE("two private segments differ: %s", yn(p1 >= 0 && p2 >= 0 && p1 != p2));
    R("shmctl(RMID private)", K(SYS_shmctl, p1, RMID, 0));
    R("shmctl(RMID private)", K(SYS_shmctl, p2, RMID, 0));
    R("shmctl(removed id)", K(SYS_shmctl, p2, STAT, 8));

    char *a = (char *)AT("shmat", id, 0, 0);
    NOTE("starts as zeros: %s", yn(!a[0] && !a[4999] && !a[8191]));
    strcpy(a, "hello"); strcpy(a + 4990, "end");
    char *b = (char *)AT("shmat(read only)", id, 0, RDONLY);
    NOTE("second view: %s %s nattch=%lu", b, b + 4990, nattch(id));
    CHILD(b[0] = 1);
    R("mprotect(read-only view to write)", K(SYS_mprotect, b, 4096, PROT_READ | PROT_WRITE));
    stat_("shmctl(STAT, attached)", id);
    CHILD(NOTE("in a child nattch=%lu", nattch(id)); strcpy(a, "child"); K(SYS_shmdt, b); NOTE("child detached one: %lu", nattch(id)));
    NOTE("the child wrote %s, nattch=%lu", a, nattch(id));
    stat_("shmctl(STAT, after the child)", id);
    char num[16], *av[] = { argv[0], num, 0 };
    snprintf(num, sizeof num, "%d", id);
    CHILD(K(SYS_execve, "/proc/self/exe", av, 0); NOTE("execve(/proc/self/exe) failed"));

    /* addresses */
    char *hole = mmap(0, 65536, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    AT("shmat(mapped address)", id, hole, 0);
    AT("shmat(mapped address, REMAP)", id, hole, REMAP);
    NOTE("it is the segment: %s, next page kept: %s", yn(!strcmp(hole, "child")), yn(!hole[8192]));
    R("shmdt(remapped)", K(SYS_shmdt, hole));
    munmap(hole, 65536);
    long h = AT("shmat(free address)", id, hole, 0);
    NOTE("where asked: %s", yn(h == (long)hole));
    K(SYS_shmdt, hole);
    AT("shmat(unaligned)", id, hole + 5, 0);
    h = AT("shmat(unaligned, RND)", id, hole + 5, RND);
    NOTE("rounded down: %s", yn(h == (long)hole));
    AT("shmat(REMAP without address)", id, 0, REMAP);
    R("munmap(first page)", K(SYS_munmap, hole, 4096));
    NOTE("nattch=%lu", nattch(id));
    R("shmdt(the rest)", K(SYS_shmdt, hole));
    R("shmdt(again)", K(SYS_shmdt, hole));
    R("shmdt(unaligned)", K(SYS_shmdt, a + 1));
    R("shmdt(second page)", K(SYS_shmdt, a + 4096));
    char *plain = mmap(0, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    R("shmdt(not a segment)", K(SYS_shmdt, plain));
    AT("shmat(bad id)", -1, 0, 0);
    AT("shmat(unknown id)", 0x7fff0000 | 0x7ffe, 0, 0);

    /* control and permissions */
    struct ds d;
    K(SYS_shmctl, id, STAT, &d);
    d.uid = 1000; d.gid = 1001; d.mode = 0400;
    R("shmctl(SET)", K(SYS_shmctl, id, SET, &d));
    stat_("shmctl(STAT, after SET)", id);
    R("shmctl(LOCK)", K(SYS_shmctl, id, LOCK, 0));
    stat_("shmctl(STAT, locked)", id);
    R("shmctl(UNLOCK)", K(SYS_shmctl, id, UNLOCK, 0));
    CHILD(K(SYS_setuid, 1000); K(SYS_shmdt, a);
          AT("shmat(owner may read)", id, 0, RDONLY); AT("shmat(owner may not write)", id, 0, 0);
          R("shmget(owner, write wanted)", K(SYS_shmget, key, 0, 0200));
          R("shmctl(SET by owner)", K(SYS_shmctl, id, SET, &d)));
    CHILD(K(SYS_setresgid, 1001, 1001, 1001); K(SYS_setuid, 2000); AT("shmat(group, no right)", id, 0, RDONLY); stat_("shmctl(STAT, no right)", id);
          R("shmctl(RMID by a stranger)", K(SYS_shmctl, id, RMID, 0)); R("shmctl(LOCK by a stranger)", K(SYS_shmctl, id, LOCK, 0)));
    d.mode = 0640;
    K(SYS_shmctl, id, SET, &d);
    CHILD(unsigned g = 1001; K(SYS_setgroups, 1, &g); K(SYS_setuid, 2000); AT("shmat(supplementary group reads)", id, 0, RDONLY); AT("shmat(and does not write)", id, 0, 0));
    R("shmctl(bad command)", K(SYS_shmctl, id, 99, 0));
    R("shmctl(negative id)", K(SYS_shmctl, -1, STAT, &d));
    R("shmctl(STAT, bad address)", K(SYS_shmctl, id, STAT, 8));
    R("shmctl(SET, bad address)", K(SYS_shmctl, id, SET, 8));
    unsigned long lim[9] = {0};
    long top = K(SYS_shmctl, 0, INFO, lim);
    NOTE("INFO: min=%lu mni=%lu max is large=%s", lim[1], lim[2], yn(lim[0] > 1ul << 30));
    int found = 0;
    for (long k = 0; k <= top; k++) found += K(SYS_shmctl, k, SHM_STAT_, &d) == id;
    NOTE("SHM_STAT finds it: %d", found);
    struct { int used, pad; unsigned long tot, rest[4]; } use;
    K(SYS_shmctl, 0, SHM_INFO_, &use);
    NOTE("SHM_INFO counts it: %s", yn(use.used >= 1 && use.tot >= 2));

    /* the contents outlive the last detach, the segment lives until it is removed and detached */
    strcpy(a, "kept");
    K(SYS_shmdt, a); K(SYS_shmdt, b);
    NOTE("nattch=%lu", nattch(id));
    a = (char *)at(id, 0, 0);
    NOTE("after the last detach: %s", a);
    CHILD(char *c = (char *)at(id, 0, 0); strcpy(c, "exited"));
    NOTE("written by one that exited: %s", a);
    R("shmctl(RMID while attached)", K(SYS_shmctl, id, RMID, 0));
    stat_("shmctl(STAT, removed)", id);
    R("shmget(key is free)", K(SYS_shmget, key, 0, 0));
    NOTE("still readable: %s", a);
    CHILD(char *c = (char *)AT("shmat(removed but attached)", id, 0, 0); NOTE("reads %s", c));
    CHILD(K(SYS_shmdt, a); NOTE("the parent still holds it: %lu", nattch(id)));
    R("shmdt(last)", K(SYS_shmdt, a));
    R("shmctl(STAT, gone)", K(SYS_shmctl, id, STAT, &d));
    long q = K(SYS_shmget, IPC_PRIVATE, 4096, 0600);
    CHILD(at(q, 0, 0); K(SYS_shmctl, q, RMID, 0); NOTE("removed in a child: %lu", nattch(q)));
    R("shmctl(STAT, gone with the child)", K(SYS_shmctl, q, STAT, &d));
    q = K(SYS_shmget, IPC_PRIVATE, 4096, 0600);
    long over = at(q, 0, 0);
    K(SYS_shmctl, q, RMID, 0);
    tr("mmap(FIXED, over the last attachment)", K(SYS_mmap, over, 4096, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == over ? 0 : -EINVAL, NULL);
    R("shmctl(STAT, gone with it)", K(SYS_shmctl, q, STAT, &d));
    R("shmget(size -1)", K(SYS_shmget, IPC_PRIVATE, -1L, 0600));
    return 0;
}
