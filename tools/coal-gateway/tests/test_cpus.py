"""COAL_CPUS: which QEMU arguments and kernel options a CPU count gives, what is refused, and that recordings keep one CPU.
A stub stands in for QEMU; no VM starts (fork, snapshot and stop at 2 CPUs: tools/harness/fork_test.py with COAL_CPUS=2)."""
import os
import sys
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import test_microvm  # noqa: E402
from coal_gateway import recorder  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine  # noqa: E402


class Cpus(test_microvm.StubQemu):
    def boot(self, cpus, machine="pc", host=4, **kw):
        with mock.patch.dict(os.environ, {"COAL_MACHINE": machine, **({} if cpus is None else {"COAL_CPUS": cpus})}), \
                mock.patch.object(os, "sched_getaffinity", lambda pid: set(range(host))):
            return self.started(**kw)

    def test_the_default_is_as_before(self):
        plain, one = self.boot(None)[1], self.boot("1")[1]
        self.assertNotIn("-smp", plain)
        self.assertNotIn("coal.smp", " ".join(plain))
        self.assertEqual([len(plain)], [len(one)])

    def test_two_cpus_for_qemu_and_for_the_kernel(self):
        for machine in ("pc", "microvm"):
            m, argv = self.boot("2", machine)
            self.assertEqual(argv[argv.index("-smp") + 1], "2")
            self.assertIn("coal.smp=2", argv[argv.index("-append") + 1].split())
            self.assertIn("-smp", m.qemu_cmd)                   # what forks and restores copy

    def test_refused(self):
        for cpus, host, why in (("0", 4, "from 1 to 16"), ("17", 32, "from 1 to 16"), ("two", 4, "from 1 to 16"), ("3", 2, "this host has 2 CPUs")):
            with self.assertRaises(ToolError) as e, mock.patch.dict(os.environ, {"COAL_CPUS": cpus}), \
                    mock.patch.object(os, "sched_getaffinity", lambda pid, n=host: set(range(n))):
                Machine().boot()
            self.assertIn(why, str(e.exception))

    def test_without_virtio_there_is_no_way_to_tell_the_kernel(self):
        with self.assertRaises(ToolError) as e, mock.patch.dict(os.environ, {"COAL_CPUS": "2"}), \
                mock.patch.object(os, "sched_getaffinity", lambda pid: {0, 1}):
            Machine(virtio="").boot()
        self.assertIn("needs virtio", str(e.exception))

    def test_recordings_are_refused_before_anything_starts(self):
        with mock.patch.dict(os.environ, {"COAL_CPUS": "2"}), mock.patch.object(recorder, "_qemu", side_effect=AssertionError("went on")):
            for call in (lambda: recorder.record_run(self.dir, "true"), lambda: recorder.Session(self.dir)):
                with self.assertRaises(ToolError) as e:
                    call()
                self.assertIn("has one CPU", str(e.exception))
        with mock.patch.dict(os.environ, {"COAL_CPUS": "1"}), mock.patch.object(recorder, "_qemu", side_effect=KeyError("went on")):
            self.assertRaises(KeyError, recorder.record_run, self.dir, "true")
            self.assertRaises(KeyError, recorder.Session, self.dir)


if __name__ == "__main__":
    unittest.main()
