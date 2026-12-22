/**
 * @file devfs.c
 * @brief Device file system: a flat directory of character devices.
 */
#include <kernel/fs/devfs.h>
#include <kernel/fs/vfs/vfs.h>
#include <kernel/drivers/display/tty.h>
#include <kernel/drivers/display/serial.h>
#include <kernel/memory/uaccess.h>
#include <kernel/lib/string.h>
#include <kernel/lib/random.h>
#include <kernel/core/vmgen.h>
#include <kernel/process/process.h>

#define MAX_DEVICES 16
#define NAME_LEN    16

static struct devfs_node {
    char name[NAME_LEN];
    const devfs_char_ops_t *ops;
} nodes[MAX_DEVICES];
static int node_count;

int devfs_register_char(const char *name, const devfs_char_ops_t *ops) {
    if (!name || !*name || strlen(name) >= NAME_LEN || strchr(name, '/') || !ops) return -EINVAL;
    for (int i = 0; i < node_count; i++)
        if (strcmp(nodes[i].name, name) == 0) return -EEXIST;
    if (node_count == MAX_DEVICES) return -ENOSPC;
    strcpy(nodes[node_count].name, name);
    nodes[node_count].ops = ops;
    node_count++;
    return 0;
}

/* ---- Driver --------------------------------------------------------------- */

static struct devfs_node shm_node = { "shm", NULL };     /* an empty directory: the mount point of /dev/shm */

static void *devfs_mount(const char *device, const char *opts) { return nodes; }
static int devfs_unmount(void *fs) { return 0; }

static int devfs_open(void *fs, const char *path, int flags, mode_t mode, vnode_t *v) {
    while (*path == '/') path++;
    if (!*path) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
        v->data = NULL;
        v->type = S_IFDIR;
        return 0;
    }
    if (strcmp(path, "shm") == 0) {
        if ((flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
        v->data = &shm_node;
        v->type = S_IFDIR;
        return 0;
    }
    for (int i = 0; i < node_count; i++) {
        if (strcmp(nodes[i].name, path) != 0) continue;
        if ((flags & O_CREAT) && (flags & O_EXCL)) return -EEXIST;
        if (nodes[i].ops->open) {
            int rc = nodes[i].ops->open(nodes[i].ops->priv);
            if (rc < 0) return rc;
        }
        v->data = &nodes[i];
        v->type = S_IFCHR;
        return 0;
    }
    return (flags & O_CREAT) ? -EACCES : -ENOENT;
}

static int devfs_close(vnode_t *v) {
    struct devfs_node *n = v->data;

    if (n && n->ops && n->ops->close) n->ops->close(n->ops->priv);
    return 0;
}

static const devfs_char_ops_t *ops_of(vnode_t *v) {
    return v->data ? ((struct devfs_node *)v->data)->ops : NULL;
}

static ssize_t devfs_read(vnode_t *v, off_t pos, void *buf, size_t len) {
    const devfs_char_ops_t *o = ops_of(v);
    return o && o->read ? o->read(o->priv, buf, len) : -EINVAL;
}

static ssize_t devfs_write(vnode_t *v, off_t pos, const void *buf, size_t len) {
    const devfs_char_ops_t *o = ops_of(v);
    return o && o->write ? o->write(o->priv, buf, len) : -EINVAL;
}

static int devfs_ioctl(vnode_t *v, uint32_t cmd, void *arg) {
    const devfs_char_ops_t *o = ops_of(v);
    return o && o->ioctl ? o->ioctl(o->priv, cmd, arg) : -ENOTTY;
}

static uint64_t devfs_poll_seq(vnode_t *v);

static uint32_t devfs_poll(vnode_t *v) {
    const devfs_char_ops_t *o = ops_of(v);
    return o && o->poll ? o->poll(o->priv) : POLLIN | POLLOUT;
}

static uint64_t devfs_poll_seq(vnode_t *v) {
    const devfs_char_ops_t *o = ops_of(v);
    return o && o->poll_seq ? o->poll_seq(o->priv) : 0;
}

static int devfs_readdir(vnode_t *dir, off_t *pos, struct vfs_dirent *out) {
    if (*pos >= 2 + node_count + (dir->data ? 0 : 1) || (dir->data && *pos >= 2)) return 0;
    if (*pos < 2) {
        strcpy(out->name, *pos == 0 ? "." : "..");
        out->type = DT_DIR;
        out->ino = 1;
    } else if (*pos - 2 == node_count) {
        strcpy(out->name, "shm");
        out->type = DT_DIR;
        out->ino = 1000;
    } else {
        strcpy(out->name, nodes[*pos - 2].name);
        out->type = DT_CHR;
        out->ino = (uint32_t)*pos;
    }
    (*pos)++;
    return 1;
}

static int devfs_getattr(vnode_t *v, struct kstat *st) {
    const devfs_char_ops_t *o = ops_of(v);
    st->st_nlink = o ? 1 : 2;
    st->st_rdev = o ? o->rdev : 0;
    st->st_ino = o ? (uint64_t)((struct devfs_node *)v->data - nodes) + 2 : v->data ? 1000 : 1;
    st->st_mode = o ? S_IFCHR | 0666 : S_IFDIR | (v->data ? 01777 : 0755);
    st->st_blksize = 1024;
    st->st_atime = st->st_mtime = st->st_ctime = vfs_time();
    return 0;
}

static vfs_driver_t devfs_driver = {
    .fs_name = "devfs",
    .magic = 0x1373,                                /* DEVFS_SUPER_MAGIC */
    .sb_flags = SB_PERMISSIVE,
    .mount = devfs_mount,
    .unmount = devfs_unmount,
    .open = devfs_open,
    .close = devfs_close,
    .read = devfs_read,
    .write = devfs_write,
    .ioctl = devfs_ioctl,
    .poll = devfs_poll,
    .poll_seq = devfs_poll_seq,
    .readdir = devfs_readdir,
    .getattr = devfs_getattr,
};

size_t devfs_readable(const vnode_t *v) {
    const devfs_char_ops_t *o = v->fs_driver == &devfs_driver && v->data ? ((struct devfs_node *)v->data)->ops : NULL;
    return o && o->readable ? o->readable(o->priv) : 0;
}

/* ---- Built-in devices ----------------------------------------------------- */

static ssize_t console_read(void *priv, void *buf, size_t len) { return tty_read(buf, len); }
static ssize_t console_write(void *priv, const void *buf, size_t len) { return tty_write(buf, len); }

/* tty_ioctl works on kernel buffers; copy the argument across the user boundary here. */
static int console_ioctl(void *priv, uint32_t cmd, void *arg) {
    union { tty_termios_t t; tty_winsize_t w; uint32_t u; } k;
    size_t size;
    bool in;
    switch (cmd) {
    case TTY_TCGETS:    size = sizeof(k.t); in = false; break;
    case TTY_TCSETS: case TTY_TCSETSW: case TTY_TCSETSF:
                        size = sizeof(k.t); in = true;  break;
    case TTY_TIOCGWINSZ: size = sizeof(k.w); in = false; break;
    case TTY_TIOCGPGRP: case TTY_FIONREAD:
                        size = sizeof(k.u); in = false; break;
    case TTY_TIOCSPGRP: size = sizeof(k.u); in = true;  break;
    default:            return -ENOTTY;
    }
    if (in && copy_from_user(&k, arg, size)) return -EFAULT;
    int rc = tty_ioctl(cmd, &k);
    if (rc == 0 && !in && copy_to_user(arg, &k, size)) return -EFAULT;
    return rc;
}

/* COM2 (/dev/ttyS1) is the link to the host MCP bridge; COM1 carries the kernel log. */
static ssize_t serial_dev_read(void *priv, void *buf, size_t len) {
    return (ssize_t)serial_port_read((int)(uintptr_t)priv, buf, len);
}
static ssize_t serial_dev_write(void *priv, const void *buf, size_t len) {
    return (ssize_t)serial_port_write((int)(uintptr_t)priv, buf, len);
}

static uint32_t console_poll(void *priv) { return POLLOUT | (tty_readable() ? POLLIN : 0); }
static uint64_t console_poll_seq(void *priv) { return tty_poll_seq(); }
static uint64_t serial_dev_poll_seq(void *priv) { return serial_port_rx_seq((int)(uintptr_t)priv); }
static uint32_t serial_dev_poll(void *priv) { return POLLOUT | (serial_port_rx_available((int)(uintptr_t)priv) ? POLLIN : 0); }

static ssize_t null_read(void *priv, void *buf, size_t len) { return 0; }
static ssize_t sink_write(void *priv, const void *buf, size_t len) { return (ssize_t)len; }
static ssize_t zero_read(void *priv, void *buf, size_t len) { memset(buf, 0, len); return (ssize_t)len; }
static size_t zero_readable(void *priv) { return SIZE_MAX; }

static ssize_t random_read(void *priv, void *buf, size_t len) {
    size_t n = MIN(len, (size_t)256);       /* short reads keep interrupts off for a bounded time */
    random_bytes(buf, n);
    return (ssize_t)n;
}
static ssize_t random_write(void *priv, const void *buf, size_t len) { random_add(buf, len); return (ssize_t)len; }

/* /dev/vmgen: reading gives the generation; root writes "<generation> <unix s> <ns>" after a restore or fork. */
static ssize_t vmgen_read(void *priv, void *buf, size_t len) {
    char text[64];
    size_t n = vmgen_format(text, sizeof text);

    n = MIN(n, len);
    memcpy(buf, text, n);
    return (ssize_t)n;
}
static ssize_t vmgen_write(void *priv, const void *buf, size_t len) {
    if (!cred_is_root(get_current_process())) return -EPERM;
    return vmgen_apply_text(buf, len) ? (ssize_t)len : -EINVAL;
}

static const devfs_char_ops_t console_ops = { console_read, console_write, console_ioctl, NULL, (5 << 8) | 1, console_poll, console_poll_seq, NULL, NULL, NULL };
static const devfs_char_ops_t null_ops    = { null_read, sink_write, NULL, NULL, (1 << 8) | 3, NULL, NULL, NULL, NULL, NULL };
static const devfs_char_ops_t zero_ops    = { zero_read, sink_write, NULL, NULL, (1 << 8) | 5, NULL, NULL, NULL, NULL, zero_readable };
static const devfs_char_ops_t random_ops  = { random_read, random_write, NULL, NULL, (1 << 8) | 8, NULL, NULL, NULL, NULL, NULL };
static const devfs_char_ops_t urandom_ops = { random_read, random_write, NULL, NULL, (1 << 8) | 9, NULL, NULL, NULL, NULL, NULL };
static const devfs_char_ops_t vmgen_ops   = { vmgen_read, vmgen_write, NULL, NULL, (10 << 8) | 250, NULL, NULL, NULL, NULL, NULL };
static const devfs_char_ops_t ttyS0_ops   = { serial_dev_read, serial_dev_write, NULL, (void *)SERIAL_COM1, (4 << 8) | 64, serial_dev_poll, serial_dev_poll_seq, NULL, NULL, NULL };
static const devfs_char_ops_t ttyS1_ops   = { serial_dev_read, serial_dev_write, NULL, (void *)SERIAL_COM2, (4 << 8) | 65, serial_dev_poll, serial_dev_poll_seq, NULL, NULL, NULL };

int devfs_init(void) {
    int rc = vfs_register_driver(&devfs_driver);
    if (rc == 0) rc = devfs_register_char("console", &console_ops);
    if (rc == 0) rc = devfs_register_char("tty", &console_ops);
    if (rc == 0) rc = devfs_register_char("null", &null_ops);
    if (rc == 0) rc = devfs_register_char("zero", &zero_ops);
    if (rc == 0) rc = devfs_register_char("random", &random_ops);
    if (rc == 0) rc = devfs_register_char("urandom", &urandom_ops);
    if (rc == 0) rc = devfs_register_char("vmgen", &vmgen_ops);
    if (rc == 0) rc = devfs_register_char("ttyS0", &ttyS0_ops);
    if (rc == 0) rc = devfs_register_char("ttyS1", &ttyS1_ops);
    return rc;
}

/* A character device by number, for device nodes made with mknod. */
int devfs_open_rdev(uint32_t rdev, vnode_t *v) {
    for (int i = 0; i < node_count; i++) {
        if (nodes[i].ops->rdev != rdev) continue;
        v->data = &nodes[i];
        v->type = S_IFCHR;
        v->fs_driver = &devfs_driver;
        return 0;
    }
    return -ENXIO;
}
