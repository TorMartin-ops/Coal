"""Which link carries the agent protocol: a virtio serial port by default, COM2 when the guest has no such port.

LinkChoice plays two guests on unix sockets (no QEMU). GuestLink boots the real kernel through Machine, once as built
and once without the virtio-console device while the kernel command line still names /dev/vport0p1, and holds the
host's reader back while replies pile up. It needs QEMU and a build
directory ($COAL_TEST_BUILD, built if empty); set COAL_TEST_NO_QEMU=1 to skip it.
"""
import base64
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
from coal_gateway.agent import AgentClient, scaled, wait_any_ready  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.frames import Decoder  # noqa: E402
from coal_gateway.machine import DEFAULT_VIRTIO, Machine, holds_back, parse_virtio  # noqa: E402
from coal_gateway.transport import parse_address  # noqa: E402


def frame(msg):
    b = json.dumps(msg).encode()
    return struct.pack("<I", len(b)) + b


class FakeGuest(threading.Thread):
    """A link's guest end: answers pings and hello when `answers`, else reads and stays silent (nobody is on that link)."""

    def __init__(self, path, answers, delay=0.0):
        super().__init__(daemon=True)
        self.answers, self.delay, self.seen = answers, delay, 0
        self.conn = None
        self.srv = socket.socket(socket.AF_UNIX)
        self.srv.bind(path)
        self.srv.listen(1)

    def run(self):
        try:
            self.conn, _ = self.srv.accept()
            dec = Decoder()
            start = time.monotonic()
            while True:
                d = self.conn.recv(4096)
                if not d:
                    return
                for msg in dec.feed(d):
                    self.seen += 1
                    if self.answers and time.monotonic() - start >= self.delay:
                        self.conn.sendall(frame({"id": msg["id"], "ok": True, "pong": True, "proto": 1,
                                                 "max_frame": 262144}))
        except OSError:                                     # close() below ended the accept or the read
            return

    def close(self):
        """Closes both sockets and waits for the thread, so no test leaves a socket for the garbage collector: its
        ResourceWarning names a random temporary path and made the output differ between two runs."""
        for s in (self.conn, self.srv):
            if s is not None:
                try:
                    s.shutdown(socket.SHUT_RDWR)
                except OSError:
                    pass
                s.close()
        self.join(5)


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
        self.addCleanup(lambda: [g.close() for g in guests])            # runs after the clients are closed
        self.addCleanup(lambda: [c.close() for c in clients])
        return guests, clients

    def test_a_message_that_cannot_be_handled_ends_the_link_with_a_reason(self):
        for bad in (b'{"event":"rx","n":"x"}', b'{"id":[1],"ok":true}', b'{"a":' + b"[" * 100000 + b"]" * 100000 + b"}"):
            here, guest = socket.socketpair()
            link = mock.Mock(recv=lambda: here.recv(1 << 20), send=here.sendall, close=here.close, credited=lambda n: None)
            client = AgentClient(link)
            sent = client.send("ping")
            guest.sendall(struct.pack("<I", len(bad)) + bad)
            start = time.monotonic()
            with self.subTest(bad=bad[:30]), self.assertRaisesRegex(ToolError, "connection to Coal was lost: bad message from agentd"):
                client.result(sent, timeout=5)
            self.assertLess(time.monotonic() - start, 4)
            self.assertFalse(client.connected)
            guest.close()

    def test_sizes_the_guest_announces_are_bounded(self):
        for sizes, want in (((-1, "x"), (1024, None)), ((1 << 40, 0), (196608, 4096)), ((True, None), (None, None)), ((131072, 262144), (131072, 262144))):
            client = AgentClient(None)
            client._dispatch({"event": "hello", "fs_chunk": sizes[0], "max_frame": sizes[1]})
            self.assertEqual((client.hello.get("fs_chunk"), client.hello.get("max_frame")), want)

    def test_the_default_is_a_serial_port_beside_the_virtio_disk(self):
        self.assertEqual(parse_virtio(DEFAULT_VIRTIO), {"blk": 3, "port": 3})
        with mock.patch.dict(os.environ):
            os.environ.pop("COAL_VIRTIO", None)
            self.assertEqual(Machine().virtio, {"blk": 3, "port": 3})
        with mock.patch.dict(os.environ, {"COAL_VIRTIO": "blk"}):
            self.assertEqual(Machine().virtio, {"blk": 3})

    def test_port_setup_is_a_virtserialport_and_keeps_com2_as_a_second_link(self):
        m = Machine(virtio="blk,port")
        args, cmdline, link = m._virtio_setup("/d/disk.img", "/w/com2.sock")
        self.assertEqual((link, m.link_kind, m.fallback_link), ("unix:/w/com2.sock", "port", "unix:/w/ttyS1.sock"))
        self.assertIn("agentd.link=/dev/vport0p1", cmdline)
        self.assertIn("virtserialport,chardev=agent0,nr=1,name=coal.agent", args)       # a port, not the console: see GuestLink
        self.assertFalse(any(a.startswith("virtconsole") for a in args))
        self.assertEqual(args[args.index("unix:/w/ttyS1.sock,server=on,wait=off") - 1], "-serial")
        self.assertTrue(holds_back(args, "com2.sock"))
        self.assertTrue(holds_back(args, "ttyS1.sock"))

    def test_console_setup_is_unchanged_but_known_to_drop(self):
        m = Machine(virtio="blk,console")
        args, cmdline, link = m._virtio_setup("/d/disk.img", "/w/com2.sock")
        self.assertEqual((link, m.link_kind, m.fallback_link), ("unix:/w/com2.sock", "console", "unix:/w/ttyS1.sock"))
        self.assertIn("agentd.link=/dev/hvc0", cmdline)
        self.assertIn("virtconsole,chardev=hvc0", args)
        self.assertFalse(holds_back(args, "com2.sock"))
        self.assertTrue(holds_back(args, "ttyS1.sock"))

    def test_port_wins_over_console_and_vsock_over_both(self):
        m = Machine(virtio="blk,console,port")
        args, cmdline, link = m._virtio_setup("/d/disk.img", "/w/com2.sock")
        self.assertEqual(m.link_kind, "port")
        self.assertIn("agentd.link=/dev/vport0p1", cmdline)
        self.assertIn("virtconsole,chardev=hvc0,nr=0", args)
        self.assertTrue(holds_back(args, "com2.sock"))
        for spec in ("blk", "blk,port,vsock=7"):
            m = Machine(virtio=spec)
            m._virtio_setup("/d/disk.img", "/w/com2.sock")
            self.assertIsNone(m.fallback_link, spec)
        self.assertEqual(m.link_kind, "vsock")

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
        self.assertLess(time.monotonic() - t, scaled(0.25))  # one round is scaled(0.3): the answer came inside the first

    def test_a_guest_that_answers_late_is_found(self):
        guests, clients = self.pair(False, True, delay=0.8)
        self.assertIs(wait_any_ready(clients, 10), clients[1])
        self.assertGreater(guests[0].seen, 1)                # the silent link was pinged every round too

    def test_nobody_answers(self):
        guests, clients = self.pair(False, False)
        t = time.monotonic()
        self.assertIsNone(wait_any_ready(clients, 0.7))
        # The wait and its rounds stretch with $COAL_TIMEOUT_SCALE, so the bound does too: the 0.7 s, the round that
        # was running when it ended, and a second of slack. A fixed 3 s failed at a scale of about 3.7.
        self.assertLess(time.monotonic() - t, scaled(0.7) + scaled(0.3) + scaled(1.0))
        self.assertEqual(clients[0].pending, {})

    def test_a_dead_guest_ends_the_wait(self):
        guests, clients = self.pair(False, False)
        self.assertIsNone(wait_any_ready(clients, 30, alive=lambda: False))

    def test_a_transfer_that_gets_no_answer_times_out_and_leaves_nothing_pending(self):
        from coal_gateway import tools
        from coal_gateway.errors import ToolError
        guests, clients = self.pair(False, False)
        c = clients[0]
        requests = (("fs.write", dict(path="/x", offset=i, data="QUJD", more=True)) for i in range(0, 30, 3))
        t = time.monotonic()
        with self.assertRaises(ToolError) as e:
            list(tools._in_flight(c, requests, 4, timeout=0.3))
        self.assertIn("no answer from agentd", str(e.exception))
        self.assertLess(time.monotonic() - t, 3)
        self.assertEqual(c.pending, {})                      # the chunks that were on their way answer into nothing
        time.sleep(0.2)
        self.assertEqual(guests[0].seen, 4)                  # and no chunk was sent after the one that got no answer

    def test_wait_ready_of_one_client(self):
        guests, clients = self.pair(True, False)
        self.assertTrue(clients[0].wait_ready(5))
        self.assertFalse(clients[1].wait_ready(0.4))


class NoPort(Machine):
    """A guest whose command line names /dev/vport0p1 but which has no virtio-console device: what a kernel without the
    port driver sees."""

    def _virtio_setup(self, disk, com2, disk_format="raw"):
        args, cmdline, link = super()._virtio_setup(disk, com2, disk_format)
        i = args.index("virtio-serial-device,max_ports=2" if self.microvm else "virtio-serial-pci,max_ports=2,disable-legacy=on") - 1
        del args[i:i + 6]                                    # -device virtio-serial-pci, -chardev agent0, -device virtserialport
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

    def test_default_guest_is_on_the_serial_port(self):
        m = Machine()
        msg = self.boot(m)
        self.assertNotIn("COM2", msg)
        self.assertEqual(m.link_file, "com2.sock")
        self.assertIn("virtio serial port", m.link_name)
        self.assertIn("agentd.link=/dev/vport0p1", m.agent.request("exec", cmd="cat /proc/cmdline")["stdout"]["text"])
        self.assertEqual(m.agent.request("exec", cmd="test -c /dev/vport0p1")["exit_code"], 0)
        self.assertEqual(m.agent.hello.get("agent"), "agentd")
        self.round_trip(m)

    def late_reader(self, m, replies=6, pause=1.5):
        """Asks for `replies` chunks of 96 KiB at once on a raw connection, reads nothing for `pause` seconds, then
        returns how many whole reply frames arrive and whether their bytes are the file's."""
        from coal_gateway import tools
        chunk = 96 * 1024
        data = os.urandom(replies * chunk)
        tools.write_bytes(m.agent, "/tmp/late.bin", data)
        m.agent.close()
        s = socket.socket(socket.AF_UNIX)
        self.addCleanup(s.close)
        s.connect(m._p(m.link_file))
        s.sendall(b"".join(frame(dict(id=i, op="fs.read", path="/tmp/late.bin", offset=i * chunk, limit=chunk)) for i in range(replies)))
        time.sleep(pause)                                    # 768 KiB of replies against a socket that holds about 180
        s.settimeout(60)
        dec, got, n = Decoder(), bytearray(len(data)), 0
        try:
            while n < replies:
                for msg in dec.feed(s.recv(65536)):
                    if "event" not in msg:
                        piece = base64.b64decode(msg["data"])
                        got[msg["offset"]:msg["offset"] + len(piece)] = piece
                        n += 1
        except (socket.timeout, ValueError, KeyError):       # the stream stopped or lost its framing
            pass
        return n, bytes(got) == data

    def test_a_late_host_reader_loses_nothing_on_the_default_link(self):
        m = Machine()
        self.boot(m)
        self.assertEqual(m.link_kind, "port")
        self.assertTrue(m.agent.read_ahead)
        self.assertEqual(self.late_reader(m), (6, True))

    def test_a_late_host_reader_loses_nothing_on_com2(self):
        m = Machine(virtio="blk")
        self.boot(m)
        self.assertTrue(m.agent.read_ahead)
        self.assertEqual(self.late_reader(m, replies=3), (3, True))

    def test_the_console_link_is_read_one_chunk_at_a_time(self):
        # a virtconsole loses replies that queue up behind a late reader (QEMU discards what the socket cannot take), so
        # the gateway never lets them queue: no read-ahead on that link
        m = Machine(virtio="blk,console")
        self.boot(m)
        self.assertEqual(m.link_kind, "console")
        self.assertFalse(m.agent.read_ahead)
        self.round_trip(m)

    def test_a_guest_that_dies_mid_transfer_is_reported_at_once(self):
        from coal_gateway import tools
        m = Machine()
        self.boot(m)
        data, errors, done = os.urandom(24 << 20), [], threading.Event()
        real_send, sent, under_way = m.agent.send, [0], threading.Event()

        def send(op, **fields):
            sent[0] += 1
            if sent[0] == 20:
                under_way.set()
            return real_send(op, **fields)

        def upload():
            try:
                tools.write_bytes(m.agent, "/root/dies.bin", data)
            except machine_mod.ToolError as e:
                errors.append(str(e))
            done.set()

        m.agent.send = send
        t = threading.Thread(target=upload, daemon=True)
        t.start()
        self.assertTrue(under_way.wait(60))                  # chunk 20 of 256: some are through, several are in flight
        m.proc.kill()
        self.assertTrue(done.wait(10), "the upload did not notice the dead guest")
        self.assertEqual(len(errors), 1)
        self.assertIn("connection to Coal was lost", errors[0])
        self.assertIn("QEMU killed by signal 9", errors[0])
        self.assertEqual(m.agent.pending, {})
        with self.assertRaises(machine_mod.ToolError):       # and the next call says the VM is gone instead of hanging
            m.need_agent()

    def test_shutdown_is_a_quit_that_qemu_obeys(self):
        # The monitor reads "quit" one byte per main-loop turn and drops the rest when the client hangs up: a gateway
        # that closed straight after sending waited its 3 s and killed QEMU, so every coal_shutdown took 3 s.
        m = Machine()
        self.boot(m)
        proc = m.proc
        t = time.monotonic()
        self.assertEqual(m.shutdown(), "stopped")
        took = time.monotonic() - t
        self.assertEqual(proc.returncode, 0, "QEMU did not exit by itself on quit (killed after the wait)")
        self.assertLess(took, scaled(1.0))                   # 5 ms on an idle host; the kill came after 3 s

    def test_guest_without_the_port_falls_back_to_com2(self):
        m = NoPort()
        msg = self.boot(m)
        self.assertIn("agentd answered on COM2", msg)
        self.assertEqual(m.link_file, "ttyS1.sock")
        self.assertIn("COM2", m.link_name)
        self.assertIn("agentd.link=/dev/vport0p1", m.agent.request("exec", cmd="cat /proc/cmdline")["stdout"]["text"])
        self.assertNotEqual(m.agent.request("exec", cmd="test -e /dev/vport0p1")["exit_code"], 0)
        self.round_trip(m)
        self.assertEqual(m.reboot(timeout=120), "rebooted; agentd is ready")       # the choice holds across a reboot
        self.round_trip(m)


if __name__ == "__main__":
    unittest.main()
