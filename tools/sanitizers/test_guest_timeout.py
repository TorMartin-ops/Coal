#!/usr/bin/env python3
"""A hung guest is found by the host, in both places that wait for one.

Debug suites (coalguest.Guest.run): Guest.run gives up after its host-side limit, dumps every vCPU (gdb) and the kernel's
threads (NMI), kills QEMU and raises GuestTimeout. The guest here hangs on purpose: QEMU's monitor stops its vCPUs, so agentd can
never answer, as with a kernel whose CPUs all spin.
Guest tests (testkit.qemu.run_guest): past the host limit the guest is dumped (gdb, NMI) and killed, and the verdict is TIMEOUT.
Needs the kit's build ($COAL_TEST_BUILD: kernel.bin, disk.img)."""
import os
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from coalguest import Guest, GuestTimeout, host_limit  # noqa: E402
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))
from testkit import qemu  # noqa: E402

BUILD = os.environ.get("COAL_TEST_BUILD") or os.path.join(HERE, "..", "..", "build", "testkit")


class HostTimeout(unittest.TestCase):
    def test_limit_follows_the_guest_budget(self):
        os.environ["COAL_TIMEOUT_SCALE"] = "2.5"
        self.assertEqual(host_limit(100), 100 * 2.5 + 60)
        os.environ["COAL_TIMEOUT_SCALE"] = "9"
        self.assertEqual(host_limit(100), 100 * 4 + 60, "capped: a larger limit would hide a hang for too long")
        del os.environ["COAL_TIMEOUT_SCALE"]
        self.assertEqual(host_limit(100), 160)

    def test_hung_guest_is_dumped_killed_and_reported(self):
        g = Guest(BUILD)
        try:
            g.boot()
            self.assertEqual(g.run("echo alive", 30).get("exit_code"), 0)
            g.monitor("stop")                                   # the hang: no vCPU runs any more
            t0 = time.monotonic()
            with self.assertRaises(GuestTimeout) as cm:
                g.run("echo never", timeout=600, host_timeout=8)   # the guest's own 600 s limit cannot help a hung guest
            waited = time.monotonic() - t0
            self.assertLess(waited, 8 + 120, "gave up at the host limit (plus the dump)")
            self.assertIn("the guest is hung", str(cm.exception))
            dump = cm.exception.dump
            self.assertRegex(dump, r"--- gdb: every vCPU|--- QEMU: every vCPU")
            if "--- gdb: every vCPU" in dump:
                self.assertIn("Thread 1", dump)
                self.assertRegex(dump, r"rip\s+0x")
            self.assertIn("--- kernel log after inject-nmi", dump)
            self.assertIn("STALL DUMP (NMI)", dump, "the guest, running again, dumped its threads")
            self.assertFalse(g.alive(), "QEMU was killed")
        finally:
            g.cleanup()


class LateDump(unittest.TestCase):
    def test_a_command_near_its_limit_is_dumped_while_it_runs(self):
        g = Guest(BUILD)
        try:
            g.boot()
            g.run("sleep 1", 30)
            self.assertEqual(g.late_dump, "", "a command that is done in time costs nothing")
            r = g.run("sleep 60", 10)
            self.assertTrue(r.get("timed_out"))
            self.assertRegex(g.late_dump, r"tgid \d+ 'coalbox' sleeping", "the dump was taken before agentd killed the command")
            self.assertIn("RIP=", g.late_dump)
        finally:
            g.cleanup()


class GuestTestTimeout(unittest.TestCase):
    def test_limit_is_the_budget_stretched_at_most_four_times(self):
        spec = qemu.GuestSpec(argv=["/usr/bin/hello"], budget_s=100)
        self.assertGreaterEqual(qemu.host_limit_s(spec), 100 + qemu.HOST_MARGIN_S)
        self.assertLessEqual(qemu.host_limit_s(spec), 100 * qemu.HOST_SCALE_CAP + qemu.HOST_MARGIN_S)

    def test_hung_guest_test_is_dumped_killed_and_a_timeout(self):
        import threading
        import tempfile
        work = tempfile.mkdtemp(prefix="coal-tk-hang-")
        spec = qemu.GuestSpec(argv=["/usr/bin/hello"], budget_s=300)

        def freeze():                                       # as soon as QEMU listens, stop every vCPU: the test never gives a result
            sock = os.path.join(work, "mon.sock")
            for _ in range(600):
                try:
                    if "paused" in qemu.monitor_cmd(sock, "stop") + qemu.monitor_cmd(sock, "info status"):
                        return
                except OSError:
                    pass
                time.sleep(0.02)
        t = threading.Thread(target=freeze)
        t.start()
        res = qemu.run_guest(spec, os.path.join(BUILD, "kernel.bin"), os.path.join(BUILD, "disk.img"), 1, workdir=work, keep=True,
                             wall_s=15)
        t.join()
        self.assertEqual(res.verdict, "TIMEOUT", res.detail)
        self.assertIn("hung", res.detail)
        self.assertRegex(res.serial, r"--- gdb: every vCPU|--- QEMU: every vCPU")
        self.assertTrue(os.path.exists(os.path.join(work, "hang.gdb")))


if __name__ == "__main__":
    unittest.main(verbosity=2)
