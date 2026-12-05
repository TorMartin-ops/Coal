"""The FIFO link of recorded sessions: capacity, both directions, end of the guest."""
import os
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway.transport import PipeTransport, make_pipe_link, parse_address  # noqa: E402


class PipeLink(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="pipelink-")
        self.base = os.path.join(self.d, "link")

    def test_parse(self):
        self.assertIsInstance(parse_address("pipe:" + self.base), PipeTransport)

    def test_one_byte_writes_far_beyond_a_socket_buffer(self):
        # QEMU's 16550 writes the guest's output one byte at a time; 100000 unread single bytes must all fit and arrive in order
        fds = make_pipe_link(self.base)
        t = PipeTransport(self.base, fds)
        t.connect()
        n = 100000
        for i in range(n):
            os.write(fds[1], bytes([i % 251]))
        got = b""
        while len(got) < n:
            got += t.recv()
        self.assertEqual(got, bytes(i % 251 for i in range(n)))
        t.close()

    def test_host_to_guest_and_end(self):
        fds = make_pipe_link(self.base)
        t = PipeTransport(self.base, fds)
        t.connect()
        t.sock.sendall(b"hello")
        with open(self.base + ".in", "rb", buffering=0) as f:
            self.assertEqual(f.read(5), b"hello")
        t.alive = lambda: False
        self.assertEqual(t.recv(), b"")
        t.close()


if __name__ == "__main__":
    unittest.main()
