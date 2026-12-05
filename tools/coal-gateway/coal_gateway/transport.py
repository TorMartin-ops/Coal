"""Byte-stream transports to agentd.

The agent protocol needs an ordered, reliable stream and nothing else, so a transport is four calls.
QEMU's COM2 chardev arrives as a unix or tcp socket; virtio-vsock is a socket of another family. The
framing, request ids and everything above are the same for all of them.
"""
import fcntl
import os
import select
import socket
import termios
import threading
import time


class Transport:
    """Interface: connect() once, then send() whole buffers and recv() chunks; b"" from recv() is end of stream."""

    def connect(self, timeout=5.0):
        raise NotImplementedError

    def send(self, data):
        raise NotImplementedError

    def recv(self):
        raise NotImplementedError

    def close(self):
        raise NotImplementedError


class SocketTransport(Transport):
    def __init__(self, family, address):
        self.family, self.address = family, address
        self.sock = None
        self.credit_timeout = 120.0  # longest wait for the guest to take a piece
        self.credit = 0             # >0: flow-controlled sends of at most this many bytes; see send()
        self._cc = threading.Condition()
        self._sent = self._got = 0

    def connect(self, timeout=5.0):
        self._sent = self._got = 0
        s = socket.socket(self.family, socket.SOCK_STREAM)
        s.settimeout(timeout)
        try:
            s.connect(self.address)
        except OSError:
            s.close()
            raise
        s.settimeout(None)
        self.sock = s

    def send(self, data):
        if not self.credit:
            self.sock.sendall(data)
            return
        # QEMU's record/replay queues chardev input without asking the serial port whether it has room, so more than the
        # 16-byte FIFO arriving before the guest runs is lost. With agentd.credit=1 the guest reports every read of the
        # link ("rx" events, see credited()); a piece is sent only when everything before it has been taken. Correct by
        # construction, whatever the timing of host and guest.
        for i in range(0, len(data), self.credit):
            piece = data[i:i + self.credit]
            with self._cc:
                self._sent += len(piece)
                self.sock.sendall(piece)
                if not self._cc.wait_for(lambda: self._got >= self._sent, timeout=self.credit_timeout):
                    raise OSError("the guest did not take %d bytes of the link input within %d s (sent %d, credited %d)" % (len(piece), self.credit_timeout, self._sent, self._got))

    def credited(self, n):
        """agentd read n bytes of the link."""
        with self._cc:
            self._got += n
            self._cc.notify_all()

    def recv(self):
        return self.sock.recv(65536)

    def close(self):
        s, self.sock = self.sock, None
        if s:
            try:
                s.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            s.close()


class HybridVsockTransport(SocketTransport):
    """A guest port behind a hybrid-vsock unix socket (Firecracker, vhost-device-vsock): connect, then "CONNECT port"."""

    def __init__(self, path, port):
        super().__init__(socket.AF_UNIX, path)
        self.port = port

    def connect(self, timeout=5.0):
        super().connect(timeout)
        self.sock.settimeout(timeout)
        try:
            self.sock.sendall(b"CONNECT %d\n" % self.port)
            reply = b""
            while not reply.endswith(b"\n"):          # one byte at a time: agentd's hello follows immediately
                c = self.sock.recv(1)
                if not c:
                    raise OSError("vsock connection refused")
                reply += c
            if not reply.startswith(b"OK"):
                raise OSError("vsock: " + reply.decode("ascii", "replace").strip())
        except OSError:
            self.close()
            raise
        self.sock.settimeout(None)


PIPE_SIZE = 1 << 20     # F_SETPIPE_SZ ceiling for unprivileged users (fs.pipe-max-size)


def make_pipe_link(base):
    """Creates the two FIFOs of a QEMU `-serial pipe:BASE` link (BASE.in: host to guest, BASE.out: guest to host) and raises
    their capacity. Returns the two descriptors, which must stay open until the guest is gone (they keep the pipes alive).

    Why not a socket: the 16550 emulation writes the guest's output to the chardev one byte at a time, and a unix stream socket
    charges every one of those writes as a separate buffer (~768 bytes of the send buffer for 1 byte). A reader that is late by a
    few hundred bytes makes the write fail with EAGAIN, and QEMU then retries from a main-loop watch at a host-time-dependent
    moment, which record/replay does not log: the recording no longer replays. A pipe merges small writes (64 KiB of output
    before it is full, 1 MiB after F_SETPIPE_SZ)."""
    fds = []
    for suffix, flags in ((".in", os.O_RDWR), (".out", os.O_RDWR)):
        path = base + suffix
        if os.path.exists(path):
            os.unlink(path)
        os.mkfifo(path, 0o600)
        fd = os.open(path, flags | os.O_NONBLOCK)
        try:
            fcntl.fcntl(fd, 1031, PIPE_SIZE)            # F_SETPIPE_SZ
        except OSError:
            pass
        fds.append(fd)
    return fds


class PipeTransport(SocketTransport):
    """The host end of a make_pipe_link() link. Reuses the credit flow control of SocketTransport through a socket-like adapter."""

    def __init__(self, base, fds=None):
        super().__init__(None, base)
        self.fds = fds
        self.backlog = 0             # largest number of unread guest output bytes seen in the FIFO
        self.alive = None            # callable: False once the guest is gone (a FIFO we hold never reaches end of file)

    def connect(self, timeout=5.0):
        self._sent = self._got = 0
        if self.fds is None:
            self.fds = make_pipe_link(self.address)
        self.sock = self

    def sendall(self, data):
        fd = self.fds[0]
        view = memoryview(data)
        while view:
            try:
                n = os.write(fd, view)
            except BlockingIOError:
                select.select([], [fd], [], 0.5)
                continue
            view = view[n:]

    def recv(self, n=65536):
        if self.fds is None:
            raise AttributeError("closed")
        fd = self.fds[1]
        while True:
            if self.fds is None:
                raise AttributeError("closed")
            r, _, _ = select.select([fd], [], [], 0.2)
            if r:
                try:
                    pend = fcntl.ioctl(fd, termios.FIONREAD, b"\0\0\0\0")
                    self.backlog = max(self.backlog, int.from_bytes(pend, "little"))
                except OSError:
                    pass
                try:
                    return os.read(fd, n)
                except BlockingIOError:
                    continue
            if self.alive is not None and not self.alive():
                try:
                    return os.read(fd, n)
                except BlockingIOError:
                    return b""

    def shutdown(self, how):
        pass

    def close(self):
        fds, self.fds, self.sock = self.fds, None, None
        for fd in fds or ():
            try:
                os.close(fd)
            except OSError:
                pass


def parse_address(spec):
    """'unix:PATH', 'tcp:HOST:PORT', 'vsock:CID:PORT' or 'hvsock:PATH:PORT' -> a new, unconnected transport."""
    kind, _, rest = spec.partition(":")
    if kind == "unix" and rest:
        return SocketTransport(socket.AF_UNIX, rest)
    if kind == "pipe" and rest:
        return PipeTransport(rest)
    if kind == "hvsock":
        path, _, port = rest.rpartition(":")
        if path and port.isdigit():
            return HybridVsockTransport(path, int(port))
    if kind in ("tcp", "vsock"):
        host, _, port = rest.rpartition(":")
        if host and port.isdigit():
            if kind == "tcp":
                return SocketTransport(socket.AF_INET, (host, int(port)))
            if host.isdigit() and hasattr(socket, "AF_VSOCK"):
                return SocketTransport(socket.AF_VSOCK, (int(host), int(port)))
    raise ValueError("address must be unix:PATH, tcp:HOST:PORT, vsock:CID:PORT or hvsock:PATH:PORT, got %r" % spec)
