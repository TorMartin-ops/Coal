"""File transfer through the gateway's chunking (tools.write_bytes, tools._read_chunks) against the real agentd on a pty:
byte-exact sizes around every boundary, chunks in flight, a chunk that fails mid-stream, uploads from several threads."""
import hashlib
import os
import sys
import threading
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from support import HostAgent  # noqa: E402
from coal_gateway import tools  # noqa: E402
from coal_gateway.errors import AgentError, ToolError  # noqa: E402

CHUNK = 96 * 1024


def read_all(agent, path, offset=0, limit=None):
    return b"".join(piece for piece, _ in tools._read_chunks(agent, path, offset, limit))


class Transfer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.fx = HostAgent()
        cls.c = cls.fx.client()
        if not cls.c.wait_ready(10):
            raise AssertionError("agentd did not answer")
        cls.c.read_ahead = True                    # the pty holds output back for a slow reader, like the links QEMU gets
        cls.dir = os.path.join(cls.fx.tmp, "files")
        os.mkdir(cls.dir)

    @classmethod
    def tearDownClass(cls):
        cls.c.close()
        cls.fx.close()

    def leftovers(self):
        return [n for n in os.listdir(self.dir) if ".agentd-" in n]

    def test_agentd_checks_offsets_so_chunks_go_out_ahead(self):
        self.assertTrue(self.c.hello.get("fs_write_offset"))
        self.assertEqual(self.c.hello.get("fs_chunk"), CHUNK)

    def test_sizes_around_every_boundary_with_and_without_chunks_in_flight(self):
        sizes = [0, 1, 4095, 4096, 4097, CHUNK - 1, CHUNK, CHUNK + 1, 2 * CHUNK, 4 * CHUNK + 1, 5 * CHUNK, 1 << 20]
        for window in (1, 4, 16):
            with mock.patch.object(tools, "WINDOW", window):
                for size in sizes:
                    data = os.urandom(size)
                    path = os.path.join(self.dir, "s%d-%d" % (window, size))
                    tools.write_bytes(self.c, path, data)
                    with open(path, "rb") as f:
                        self.assertEqual(hashlib.sha256(f.read()).digest(), hashlib.sha256(data).digest(), (window, size))
                    self.assertEqual(read_all(self.c, path), data, (window, size))
        self.assertEqual(self.leftovers(), [])

    def test_slices(self):
        data = os.urandom(3 * CHUNK + 1234)
        path = os.path.join(self.dir, "slices")
        tools.write_bytes(self.c, path, data)
        for offset, limit in ((0, 1), (0, CHUNK), (1, CHUNK), (CHUNK - 1, 2), (CHUNK, 2 * CHUNK + 1234), (5, 3 * CHUNK), (len(data) - 1, 10),
                              (len(data), 10), (len(data) + 5, 10), (0, 10 * CHUNK), (7, None), (2 * CHUNK + 1, None)):
            self.assertEqual(read_all(self.c, path, offset, limit), data[offset:None if limit is None else offset + limit], (offset, limit))

    def test_a_small_file_is_one_request_each_way(self):
        path = os.path.join(self.dir, "small")
        with mock.patch.object(self.c, "send", wraps=self.c.send) as send:
            tools.write_bytes(self.c, path, b"x" * 1024)
            self.assertEqual(read_all(self.c, path), b"x" * 1024)
            self.assertEqual([call.args[0] for call in send.call_args_list], ["fs.write", "fs.read"])
        with mock.patch.object(self.c, "send", wraps=self.c.send) as send:                 # exact multiples end without an extra request
            tools.write_bytes(self.c, path, b"y" * (2 * CHUNK))
            self.assertEqual(len(read_all(self.c, path)), 2 * CHUNK)
            self.assertEqual([call.args[0] for call in send.call_args_list], ["fs.write"] * 2 + ["fs.read"] * 2)

    def test_a_chunk_that_fails_mid_stream_fails_the_upload_and_keeps_the_old_file(self):
        path = os.path.join(self.dir, "midstream")
        tools.write_bytes(self.c, path, b"old content")
        data = os.urandom(6 * CHUNK)
        real_send, n = self.c.send, [0]

        def send(op, **fields):
            if op == "fs.write":
                n[0] += 1
                if n[0] == 3:
                    fields["data"] = "!not base64!"            # the third chunk arrives damaged; three more are already on the way
            return real_send(op, **fields)

        with mock.patch.object(self.c, "send", send), self.assertRaises(AgentError):
            tools.write_bytes(self.c, path, data)
        self.c.request("ping")                                 # everything in flight has been answered
        with open(path, "rb") as f:
            self.assertEqual(f.read(), b"old content")
        self.assertEqual(self.leftovers(), [])
        self.assertEqual(self.c.pending, {})
        tools.write_bytes(self.c, path, data)                  # the retry starts over and is whole
        self.assertEqual(read_all(self.c, path), data)

    def test_an_agentd_without_the_offset_check_gets_one_chunk_at_a_time(self):
        path = os.path.join(self.dir, "old-agentd")
        data = os.urandom(3 * CHUNK)
        in_flight, most = [0], [0]
        real_send, real_result = self.c.send, self.c.result

        def send(op, **fields):
            in_flight[0] += 1
            most[0] = max(most[0], in_flight[0])
            return real_send(op, **fields)

        def result(sent, *a, **kw):
            try:
                return real_result(sent, *a, **kw)
            finally:
                in_flight[0] -= 1

        with mock.patch.object(self.c, "hello", {"fs_chunk": CHUNK}), mock.patch.object(self.c, "send", send), \
                mock.patch.object(self.c, "result", result):
            tools.write_bytes(self.c, path, data)
        self.assertEqual(most[0], 1)
        self.assertEqual(read_all(self.c, path), data)

    def test_downloads_are_raw_only_from_an_agentd_that_offers_it(self):
        path = os.path.join(self.dir, "raw-or-not")
        data = os.urandom(2 * CHUNK + 5)
        tools.write_bytes(self.c, path, data)
        old = {k: v for k, v in self.c.hello.items() if k != "fs_read_raw"}
        for hello, raw in ((self.c.hello, True), (old, False)):
            forms = []
            real = self.c.result

            def result(sent, *a, **kw):
                r = real(sent, *a, **kw)
                forms.append("raw" in r)
                return r

            with mock.patch.object(self.c, "hello", hello), mock.patch.object(self.c, "result", result):
                self.assertEqual(read_all(self.c, path), data)
            self.assertEqual(forms, [raw] * 3)

    def test_a_reply_cut_short_fails_the_read(self):
        path = os.path.join(self.dir, "cut")
        tools.write_bytes(self.c, path, b"0123456789")
        real = self.c.result

        def result(sent, *a, **kw):
            r = real(sent, *a, **kw)
            r["data"] = r["data"][:-1]
            return r

        with mock.patch.object(self.c, "result", result), self.assertRaises(ToolError):
            read_all(self.c, path)

    def test_reads_wait_for_each_reply_on_a_link_that_may_drop(self):
        path = os.path.join(self.dir, "no-read-ahead")
        data = os.urandom(5 * CHUNK)
        tools.write_bytes(self.c, path, data)
        for read_ahead, most_expected in ((False, 1), (True, tools.WINDOW)):
            in_flight, most = [0], [0]
            real_send, real_result = self.c.send, self.c.result

            def send(op, **fields):
                in_flight[0] += 1
                most[0] = max(most[0], in_flight[0])
                return real_send(op, **fields)

            def result(sent, *a, **kw):
                try:
                    return real_result(sent, *a, **kw)
                finally:
                    in_flight[0] -= 1

            with mock.patch.object(self.c, "read_ahead", read_ahead), mock.patch.object(self.c, "send", send), \
                    mock.patch.object(self.c, "result", result):
                self.assertEqual(read_all(self.c, path), data)
            self.assertEqual(most[0], most_expected, read_ahead)

    def test_append_is_sent_one_chunk_at_a_time_and_in_order(self):
        path = os.path.join(self.dir, "appended")
        a, b = os.urandom(2 * CHUNK + 5), os.urandom(CHUNK + 1)
        tools.write_bytes(self.c, path, a)
        tools.write_bytes(self.c, path, b, append=True)
        self.assertEqual(read_all(self.c, path), a + b)

    def test_uploads_from_several_threads_do_not_end_each_other(self):
        blobs = {os.path.join(self.dir, "thread%d" % i): os.urandom((i % 3 + 1) * CHUNK + i) for i in range(6)}
        errors = []

        def work(path, data):
            try:
                tools.write_bytes(self.c, path, data)
            except ToolError as e:
                errors.append(str(e))

        threads = [threading.Thread(target=work, args=item) for item in blobs.items()]
        for t in threads:
            t.start()
        for t in threads:
            t.join(60)
        self.assertEqual(errors, [])
        for path, data in blobs.items():
            self.assertEqual(read_all(self.c, path), data, path)
        self.assertEqual(self.leftovers(), [])


class RecordedLink(unittest.TestCase):
    def test_a_recorded_link_carries_base64_whatever_is_asked(self):
        fx = HostAgent(cmdline="root=vda agentd.credit=1")
        self.addCleanup(fx.close)
        c = fx.client()
        c.transport.credit = 12
        self.addCleanup(c.close)
        self.assertTrue(c.wait_ready(10))
        self.assertNotIn("fs_read_raw", c.hello)
        self.assertNotIn("fs_write_raw", c.hello)
        path = os.path.join(fx.tmp, "f")
        with open(path, "wb") as f:
            f.write(b"\0data")
        r = c.request("fs.read", path=path, raw_reply=True)
        self.assertEqual((r["data"], "raw" in r), ("AGRhdGE=", False))


if __name__ == "__main__":
    unittest.main()
