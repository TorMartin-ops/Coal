/**
 * @file unix.h
 * @brief AF_UNIX sockets: stream, datagram and sequenced packet, in the file system and the abstract namespace.
 *
 * The system call layer copies addresses, payload and control data across the user boundary; everything here
 * works on kernel buffers. Descriptors in flight (SCM_RIGHTS) travel as references to open file descriptions.
 */
#ifndef KERNEL_NET_UNIX_H
#define KERNEL_NET_UNIX_H

#include <kernel/fs/vfs/sys_file.h>

#define SOCK_SEQPACKET  5
#define UNIX_PATH_MAX   108
#define UNIX_ADDR_MAX   (2 + UNIX_PATH_MAX)
#define UNIX_MAX_FDS    253

#define SCM_RIGHTS      1
#define SCM_CREDENTIALS 2

struct ucred { int32_t pid; uint32_t uid, gid; };

/** Control data of one message. */
struct unix_ctl {
    struct ucred cred;
    bool         has_cred;              /* send: the sender gave credentials; recv: SCM_CREDENTIALS is due */
    int          nfiles;
    sys_file_t  *files[UNIX_MAX_FDS];   /* references held until installed or unix_ctl_release() */
};

bool unix_is_socket(sys_file_t *sf);
int  unix_create(int type_and_flags, int protocol);                 /* new descriptor */
int  unix_socketpair(int type_and_flags, int protocol, int fds[2]);
int  unix_bind(sys_file_t *sf, const void *addr, size_t len);
int  unix_connect(sys_file_t *sf, const void *addr, size_t len);
int  unix_listen(sys_file_t *sf, int backlog);
int  unix_accept(sys_file_t *sf, int flags, void *addr, size_t *len);   /* new descriptor */
int  unix_getname(sys_file_t *sf, bool peer, void *addr, size_t *len);
int  unix_shutdown(sys_file_t *sf, int how);
/** addr: destination of a datagram (NULL: the connected peer). ctl may be NULL. Returns bytes sent or -errno. */
ssize_t unix_send(sys_file_t *sf, const void *buf, size_t len, int flags, const void *addr, size_t alen, struct unix_ctl *ctl);
/** addr receives the sender's address (*alen: size of the buffer in, address length out; NULL ignored). */
ssize_t unix_recv(sys_file_t *sf, void *buf, size_t len, int flags, void *addr, size_t *alen, struct unix_ctl *ctl, int *msg_flags);
int  unix_setopt(sys_file_t *sf, int level, int name, const void *val, size_t len);
int  unix_getopt(sys_file_t *sf, int level, int name, void *val, size_t *len);
/** The largest single message: unlimited (-1) for streams. */
int  unix_msg_limit(sys_file_t *sf, size_t *limit);
/**
 * Descriptor cycles. A socket that is only reachable through descriptors in flight is garbage. It can appear only when
 * a holder of a socket's open file goes away: unix_put_ref() drops a reference to a socket's open file (true: it was
 * the last, the caller closes it) and notes whether a pass is needed, and unix_gc() frees what only the queues keep alive.
 */
bool unix_put_ref(sys_file_t *sf);
void unix_gc(void);
void unix_ctl_release(struct unix_ctl *ctl);

#endif
