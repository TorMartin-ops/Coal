"""Which link carries the agent protocol: the virtio console by default, COM2 when the guest has no console.

LinkChoice plays two guests on unix sockets (no QEMU). GuestLink boots the real kernel through Machine, once as built
and once without the virtconsole device while the kernel command line still names /dev/hvc0. It needs QEMU and a build
directory ($COAL_TEST_BUILD, built if empty); set COAL_TEST_NO_QEMU=1 to skip it.
"""
import json
import os
import shutil
import socket
import struct
import sys
import tempfile
import threading
import time
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import machine as machine_mod  # noqa: E402
from coal_gateway.agent import AgentClient, wait_any_ready  # noqa: E402
from coal_gateway.frames import Decoder  # noqa: E402
from coal_gateway.machine import DEFAULT_VIRTIO, Machine, parse_virtio  # noqa: E402
from coal_gateway.transport import parse_address  # noqa: E402


def frame(msg):
    b = json.dumps(msg).encode()
    return struct.pack("<I", len(b)) + b


class FakeGuest(threading.Thread):
    """A link's guest end: answers pings and hello when `answers`, else reads and stays silent (nobody is on that link)."""

    def __init__(self, path, answers, delay=0.0):
        super().__init__(daemon=True)
        self.answers, self.delay, self.seen = answers, delay, 0
        self.srv = socket.socket(socket.AF_UNIX)
        self.srv.bind(path)
        self.srv.listen(1)

    def run(self):
        conn, _ = self.srv.accept()
        dec = Decoder()
        start = time.monotonic()
        while True:
            d = conn.recv(4096)
            if not d:
                return
            for msg in dec.feed(d):
                self.seen += 1
                if self.answers and time.monotonic() - start >= self.delay:
                    conn.sendall(frame({"id": msg["id"], "ok": True, "pong": True, "proto": 1, "max_frame": 262144}))


class LinkChoice(unittest.TestCase):
    def setUp(self):
        self.d = tempfile.mkdtemp(prefix="link-test-")
        self.addCleanup(shutil.rmtree, self.d, True)

    def pair(self, first_answers, second_answers, delay=0.0):
        guests, clients = [], []
        for name, answers in (("a.sock", first_answers), ("b.sock", second_answers)):
            path = os.path.join(self.d, name)
            guests.append(FakeGuest(path, answers, delay))
            guests[-1].start()
            clients.append(AgentClient(parse_address("unix:" + path)))
        self.addCleanup(lambda: [c.close() for c in clients])
        return guests, clients

    def test_the_default_is_the_console_beside_the_virtio_disk(self):
        self.assertEqual(parse_virtio(DEFAULT_VIRTIO), {"blk": 3, "console": 3})
        with mock.patch.dict(os.environ):
            os.environ.pop("COAL_VIRTIO", None)
            self.assertEqual(Machine().virtio, {"blk": 3, "console": 3})
        with mock.patch.dict(os.environ, {"COAL_VIRTIO": "blk"}):
            self.assertEqual(Machine().virtio, {"blk": 3})

    def test_console_setup_keeps_com2_as_a_second_link(self):
        m = Machine(virtio="blk,console")
        args, cmdline, link = m._virtio_setup("/d/disk.img", "/w/com2.sock")
        self.assertEqual(link, "unix:/w/com2.sock")
        self.assertEqual(m.fallback_link, "unix:/w/ttyS1.sock")
        self.assertIn("agentd.link=/dev/hvc0", cmdline)
        self.assertIn("unix:/w/ttyS1.sock,server=on,wait=off", args)
        self.assertEqual(args[args.index("unix:/w/ttyS1.sock,server=on,wait=off") - 1], "-serial")

    def test_other_setups_have_one_link(self):
        for spec in ("blk", "blk,console,vsock=7"):
            m = Machine(virtio=spec)
            m._virtio_setup("/d/disk.img", "/w/com2.sock")
            self.assertIsNone(m.fallback_link, spec)

    def test_the_answering_link_wins(self):
        for first, second in ((True, False), (False, True)):
            guests, clients = self.pair(first, second)
            got = wait_any_ready(clients, 5)
            self.assertIs(got, clients[0 if first else 1])
            self.assertTrue(got.hello)
            self.d = tempfile.mkdtemp(prefix="link-test-")
            self.addCleanup(shutil.rmtree, self.d, True)

    def test_a_silent_first_link_does_not_delay_the_second(self):
        guests, clients = self.pair(False, True)
        t = time.monotonic()
        self.assertIs(wait_any_ready(clients, 5), clients[1])
        self.assertLess(time.monotonic() - t, 0.25)          # one round is 0.3 s: the answer came inside the first

    def test_a_guest_that_answers_late_is_found(self):
        guests, clients = self.pair(False, True, delay=0.8)
        self.assertIs(wait_any_ready(clients, 10), clients[1])
        self.assertGreater(guests[0].seen, 1)                # the silent link was pinged every round too

    def test_nobody_answers(self):
        guests, clients = self.pair(False, False)
        t = time.monotonic()
        self.assertIsNone(wait_any_ready(clients, 0.7))
        self.assertLess(time.monotonic() - t, 3)
        self.assertEqual(clients[0].pending, {})

    def test_a_dead_guest_ends_the_wait(self):
        guests, clients = self.pair(False, False)
        self.assertIsNone(wait_any_ready(clients, 30, alive=lambda: False))

    def test_wait_ready_of_one_client(self):
        guests, clients = self.pair(True, False)
        self.assertTrue(clients[0].wait_ready(5))
        self.assertFalse(clients[1].wait_ready(0.4))


class NoConsole(Machine):
    """A guest whose command line names /dev/hvc0 but which has no virtio console: what a kernel without the driver sees."""

    def _virtio_setup(self, disk, com2, disk_format="raw"):
        args, cmdline, link = super()._virtio_setup(disk, com2, disk_format)
        i = args.index("virtio-serial-pci,disable-legacy=on") - 1
        del args[i:i + 6]                                    # -device virtio-serial-pci, -chardev hvc0, -device virtconsole
        return args, cmdline, link


@unittest.skipIf(os.environ.get("COAL_TEST_NO_QEMU"), "COAL_TEST_NO_QEMU is set")
@unittest.skipUnless(shutil.which("qemu-system-x86_64"), "qemu-system-x86_64 not available")
class GuestLink(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build = os.environ.get("COAL_TEST_BUILD", os.path.join(tempfile.gettempdir(), "coal-gateway-test-build"))
        cls.env = mock.patch.dict(os.environ, {"COAL_BUILD_DIR": cls.build, "COAL_ACCEL": "tcg"})
        cls.env.start()
        os.environ.pop("COAL_VIRTIO", None)

    @classmethod
    def tearDownClass(cls):
        cls.env.stop()

    def boot(self, m):
        self.addCleanup(m.shutdown)
        try:
            return m.boot(snapshot=True, timeout=120)
        except machine_mod.ToolError as e:
            if "build failed" in str(e):
                self.skipTest("cannot build Coal OS: %s" % str(e)[-300:])
            raise

    def round_trip(self, m):
        from coal_gateway import tools
        data = os.urandom(5000)
        tools.write_bytes(m.agent, "/tmp/link-test.bin", data)
        got = b"".join(piece for piece, _ in tools._read_chunks(m.agent, "/tmp/link-test.bin", 0, None))
        self.assertEqual(got, data)

    def test_default_guest_is_on_the_console(self):
        m = Machine()
        msg = self.boot(m)
        self.assertNotIn("COM2", msg)
        self.assertEqual(m.link_file, "com2.sock")
        self.assertIn("virtio console", m.link_name)
        self.assertIn("agentd.link=/dev/hvc0", m.agent.request("exec", cmd="cat /proc/cmdline")["stdout"]["text"])
        self.assertEqual(m.agent.request("exec", cmd="test -e /dev/hvc0")["exit_code"], 0)
        self.assertEqual(m.agent.hello.get("agent"), "agentd")
        self.round_trip(m)

    def test_guest_without_a_console_falls_back_to_com2(self):
        m = NoConsole()
        msg = self.boot(m)
        self.assertIn("agentd answered on COM2", msg)
        self.assertEqual(m.link_file, "ttyS1.sock")
        self.assertIn("COM2", m.link_name)
        self.assertIn("agentd.link=/dev/hvc0", m.agent.request("exec", cmd="cat /proc/cmdline")["stdout"]["text"])
        self.assertNotEqual(m.agent.request("exec", cmd="test -e /dev/hvc0")["exit_code"], 0)
        self.round_trip(m)
        self.assertEqual(m.reboot(timeout=120), "rebooted; agentd is ready")       # the choice holds across a reboot
        self.round_trip(m)


if __name__ == "__main__":
    unittest.main()
