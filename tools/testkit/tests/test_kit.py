"""Tests of the test kit itself: admission, QEMU arguments, determinism rules, no retries, reports. No QEMU needed."""
import os
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import types
import unittest
import xml.dom.minidom
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

from testkit import cli, qemu, report, repro, runner, slots, suites  # noqa: E402
from testkit.model import FAIL, NONDET, PASS, Test  # noqa: E402

FAKE_BUILD = types.SimpleNamespace(dir="/tmp", reset_disk=lambda: None)


class DirLock(unittest.TestCase):
    """A build or results directory belongs to one coaltest at a time, and the lock goes with its holder."""

    def test_second_holder_is_refused_and_a_dead_one_releases(self):
        d = tempfile.mkdtemp()
        probe = ("import sys; sys.path.insert(0, %r); from testkit import cli; cli.lock_dir(%r, 'build directory')" % (os.path.dirname(HERE), d))
        holder = subprocess.Popen([sys.executable, "-c", probe + "; import time; print('held', flush=True); time.sleep(60)"], stdout=subprocess.PIPE, text=True)
        try:
            self.assertEqual(holder.stdout.readline().strip(), "held")
            second = subprocess.run([sys.executable, "-c", probe], capture_output=True, text=True)
            self.assertEqual(second.returncode, 2)
            self.assertIn("in use by coaltest pid %d" % holder.pid, second.stderr)
        finally:
            holder.kill()
            holder.wait()
        self.assertEqual(subprocess.run([sys.executable, "-c", probe], capture_output=True, text=True).returncode, 0)


class IoDelay(unittest.TestCase):
    """--io-delay puts coal.iodelay= on every guest's command line; a test's own setting wins, and several CPUs get none."""

    def tearDown(self):
        qemu.IO_DELAY, qemu.SMP = "", 1

    def test_command_line(self):
        spec = qemu.GuestSpec(argv=["/usr/bin/hello"])
        self.assertFalse(any("iodelay" in w for w in qemu.kernel_cmdline(spec, 1)))
        qemu.IO_DELAY = "200:3"
        self.assertIn("coal.iodelay=200:3", qemu.kernel_cmdline(spec, 1))
        own = qemu.GuestSpec(argv=["/usr/bin/hello"], cmdline=["coal.iodelay=1000:2"])
        self.assertEqual([w for w in qemu.kernel_cmdline(own, 1) if "iodelay" in w], ["coal.iodelay=1000:2"])
        qemu.SMP = 2
        self.assertFalse(any("iodelay" in w for w in qemu.kernel_cmdline(spec, 1)))


class SlotDir(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.saved = {k: os.environ.pop(k, None) for k in (slots.HELD_ENV,)}
        os.environ.update(COAL_TESTKIT_SLOT_DIR=os.path.join(self.tmp, "slots"), COAL_TESTKIT_SLOTS="2")

    def tearDown(self):
        for k in ("COAL_TESTKIT_SLOT_DIR", "COAL_TESTKIT_SLOTS"):
            os.environ.pop(k, None)
        os.environ.update({k: v for k, v in self.saved.items() if v})


class Slots(SlotDir):
    @staticmethod
    def busy():
        return [st["busy"] for st in slots.status()]

    def test_holder_is_recorded(self):
        s = slots.acquire("unit", lease_s=7)
        st = slots.status()[s.index]
        self.assertEqual((st["pid"], st["label"], st["lease_s"], st["overdue"]), (os.getpid(), "unit", 7, False))
        s.release()
        s = slots.acquire("late", lease_s=-1)               # a lease that is already over is reported
        self.assertTrue(slots.status()[s.index]["overdue"])
        s.release()

    def test_a_waiter_is_told_once(self):
        a, b, told = slots.acquire(), slots.acquire(), []
        c = slots.acquire(waiting=lambda: (told.append(1), a.release(), b.release()))
        c.release()
        slots.acquire(waiting=lambda: told.append(2)).release()
        self.assertEqual(told, [1])

    def test_two_slots_then_queue(self):
        a, b = slots.acquire(), slots.acquire()
        self.assertEqual({a.index, b.index}, {0, 1})
        got = []
        t = threading.Thread(target=lambda: got.append(slots.acquire()))
        t.start()
        time.sleep(0.3)
        self.assertEqual(got, [], "a third guest must wait while both slots are taken")
        self.assertEqual(self.busy(), [True, True])
        a.release()
        b.release()
        t.join(5)
        self.assertEqual(len(got), 1)
        got[0].release()
        self.assertEqual(self.busy(), [False, False])

    def test_shell_flock_convention(self):
        """`flock slots/0 CMD` holds slot 0 for other agents, as the coordinator's convention says."""
        s = slots.acquire()
        s.release()
        p = subprocess.Popen(["flock", os.path.join(slots.slot_dir(), "0"), "sleep", "2"])
        time.sleep(0.3)
        self.assertTrue(slots.status()[0]["busy"])
        self.assertEqual(slots.status()[0]["pid"], p.pid, "the holder of a shell flock is found through /proc/locks")
        self.assertEqual(slots.acquire().index, 1)
        p.wait()

    def test_a_slot_file_that_is_a_link_is_refused(self):
        """Whoever can write to the directory could otherwise have any file of ours emptied and made mode 0666."""
        victim = os.path.join(self.tmp, "private")
        with open(victim, "w") as f:
            f.write("keep")
        os.chmod(victim, 0o600)
        os.mkdir(slots.slot_dir())
        os.symlink(victim, os.path.join(slots.slot_dir(), "0"))
        try:
            with self.assertRaisesRegex(OSError, "symbolic link: remove it"):
                slots.acquire().release()
        finally:
            with open(victim) as f:
                self.assertEqual((f.read(), oct(os.stat(victim).st_mode & 0o777)), ("keep", "0o600"))

    def test_the_default_directory_is_the_users_own(self):
        del os.environ["COAL_TESTKIT_SLOT_DIR"]
        self.assertEqual(slots.slot_dir(), "/tmp/coal-testkit-%d" % os.getuid())
        d = os.path.join(self.tmp, "mine")
        with mock.patch.object(slots, "slot_dir", lambda: d):
            slots.acquire().release()
            self.assertEqual(oct(os.stat(d).st_mode & 0o777), "0o700")
            os.chmod(d, 0o777)                               # as if somebody else had made it for us
            with self.assertRaisesRegex(OSError, "not a private directory"):
                slots.acquire()
            os.rename(d, d + ".real")
            os.chmod(d + ".real", 0o700)
            os.symlink(d + ".real", d)
            with self.assertRaisesRegex(OSError, "not a private directory"):
                slots.acquire()

    def test_the_replay_script_checks_the_directory_too(self):
        """replay.sh of a failure bundle waits for a slot with flock, which would follow a link and make a file behind it."""
        d, bins, victim = (os.path.join(self.tmp, n) for n in ("mine", "bin", "victim"))
        os.mkdir(bins)
        for name in ("flock", "qemu-system-x86_64"):
            with open(os.path.join(bins, name), "w") as f:
                f.write("#!/bin/sh\necho %s\n" % name)
            os.chmod(os.path.join(bins, name), 0o755)
        sh = os.path.join(self.tmp, "replay.sh")
        with open(sh, "w") as f:
            f.write(repro.replay_script([], 6).replace("/tmp/coal-testkit-$(id -u)", d))
        env = {k: v for k, v in os.environ.items() if k != "COAL_TESTKIT_SLOT_DIR"}

        def run(**more):
            return subprocess.run(["sh", sh], capture_output=True, text=True, env=dict(env, PATH=bins + ":" + os.environ["PATH"], **more))
        self.assertIn("flock", run().stdout)
        os.symlink(victim, os.path.join(d, "0"))
        self.assertIn("COAL_TESTKIT_SLOT_DIR", run().stderr)
        os.unlink(os.path.join(d, "0"))
        os.chmod(d, 0o777)
        r = run()
        self.assertEqual((r.returncode, r.stdout), (1, ""))
        self.assertIn("flock", run(COAL_TESTKIT_SLOT_DIR=d).stdout, "a directory the operator named is his choice")

    def test_children_inherit(self):
        s = slots.acquire()
        os.environ.update(slots.held_env(s))
        try:
            child = slots.acquire()
            self.assertIsNone(child.fd)               # no second slot for the same process tree
            child.release()
            self.assertEqual(self.busy().count(True), 1)
        finally:
            del os.environ[slots.HELD_ENV]
            s.release()

    def test_default_is_cores_minus_one(self):
        os.environ.pop("COAL_TESTKIT_SLOTS")
        self.assertEqual(slots.slot_count(), max(1, (os.cpu_count() or 2) - 1))


class QemuArgs(unittest.TestCase):
    def args(self, **kw):
        return qemu.build_args(qemu.GuestSpec(argv=["/usr/bin/hello"], **kw), "k.bin", "d.img", "/w", 7)

    def test_determinism_flags(self):
        a = " ".join(self.args())
        for want in ("-icount shift=6,sleep=off,align=off", "-rtc base=2026-01-01T00:00:00,clock=vm", "coal.seed=7",
                     "coal.test=/usr/bin/hello", "-nic none", "-pidfile /w/qemu.pid", "driver=blkreplay", "snapshot=on",
                     "-accel tcg,thread=single"):
            self.assertIn(want, a)

    def test_record_replay_differ_only_in_icount(self):
        run = self.args()
        rec = qemu.build_args(qemu.GuestSpec(argv=["/usr/bin/hello"]), "k.bin", "d.img", "/w", 7, "record", "r.bin")
        rep = qemu.build_args(qemu.GuestSpec(argv=["/usr/bin/hello"]), "k.bin", "d.img", "/w", 7, "replay", "r.bin")
        strip = lambda a: [x for x in a if "icount" not in x and not x.startswith("shift=")]    # noqa: E731
        self.assertEqual(strip(rec), strip(rep))                    # one topology for record and replay
        self.assertIn("shift=6,rr=record,rrfile=r.bin", rec)
        self.assertIn("root=ram coal.seed=7 coal.budget=120 coal.test=/usr/bin/hello", rec)    # root disk in guest RAM
        self.assertIn("-initrd", rec)
        self.assertNotIn("-drive", rec)
        self.assertIn("-drive", run)

    def test_profiles(self):
        self.assertIn("virtio-blk-pci,drive=img,disable-legacy=on", self.args(profile="virtio"))
        micro = " ".join(self.args(profile="microvm"))
        self.assertIn("-machine microvm", micro)
        self.assertIn("virtio_mmio.device=512@0xfeb02e00:28", micro)

    def test_only_the_line_with_the_key_of_the_run_is_the_result(self):
        key = qemu.new_key()
        real = "@@COALTEST exit=1 signal=0 timeout=0 ns=5 key=" + key
        for forged in ("@@COALTEST exit=0 signal=0 timeout=0 ns=1", "@@COALTEST exit=0 signal=0 timeout=0 ns=1 key=" + "0" * 32,
                       "@@COALTEST exit=0 signal=0 timeout=0 ns=1 key="):
            for text in (forged + "\n" + real, real + "\n" + forged):
                self.assertEqual(qemu.find_result(text, key).group(1), "1")
            self.assertIsNone(qemu.find_result(forged, key))
            self.assertIsNone(qemu.find_result(forged, ""))
        self.assertNotEqual(key, qemu.new_key())
        self.assertTrue(qemu.kernel_cmdline(qemu.GuestSpec(argv=["/x"], key=key), 1)[0] == "coal.key=" + key)

    def test_what_init_reported_comes_first(self):
        """A program that was told the key can print the line; it has no way to the debug console, where init's own report arrives."""
        d = tempfile.mkdtemp(prefix="kit-result-")
        self.addCleanup(shutil.rmtree, d, True)
        self.assertIsNone(qemu.init_result(d))
        for said, want in (("exit=4 signal=0 timeout=0 ns=5\n", "4"), ("", None), ("exit=4 signal=0", None), ("exit=0 signal=0 timeout=0 ns=5\n" * 2, None)):
            with open(os.path.join(d, "result.log"), "w") as f:
                f.write(said)
            m = qemu.init_result(d)
            self.assertEqual(m and m.group(1), want, said)
        line = "@@COALTEST exit=%d signal=0 timeout=0 ns=5 key=" + "0" * 32
        self.assertEqual(qemu.find_result("%s\n%s\n" % (line % 0, line % 4), "0" * 32).group(1), "4", "init speaks last")
        self.assertIn("file:", self.args()[self.args().index("-debugcon") + 1])

    def test_normalize_drops_only_timestamps(self):
        a = "[    0.006] [INFO ] vfs: mounted\nok\n@@COALTEST exit=0 signal=0 timeout=0 ns=123 key=0123456789abcdef"
        b = "[    0.007] [INFO ] vfs: mounted\nok\n@@COALTEST exit=0 signal=0 timeout=0 ns=999 key=fedcba9876543210"
        self.assertEqual(qemu.normalize(a), qemu.normalize(b))
        self.assertNotEqual(qemu.normalize(a), qemu.normalize(b.replace("ok", "bad")))


class Rules(unittest.TestCase):
    """Determinism rules, with host commands standing in for guests."""

    @staticmethod
    def read(path):
        with open(path) as f:
            return f.read()

    def ctx(self, repeat=3, seeds=(1,)):
        return runner.Context(suites.REPO, FAKE_BUILD, "/tmp", list(seeds), repeat)

    def py(self, code, **kw):
        return Test("t", "x", cmd=[sys.executable, "-c", code], **kw)

    def test_identical_runs_pass(self):
        r = runner.run_test(self.py("print('same')", deterministic=True), self.ctx())
        self.assertEqual((r.verdict, len(r.runs)), (PASS, 3))

    def test_changing_output_is_nondeterminism_with_a_diff(self):
        r = runner.run_test(self.py("import os;print(os.getpid())", deterministic=True), self.ctx())
        self.assertEqual(r.verdict, NONDET)
        self.assertIn("---", r.diff)

    def test_flapping_verdict_is_nondeterminism_and_there_is_no_retry(self):
        counter = tempfile.mktemp()
        code = ("import os,sys;p=%r;n=int(open(p).read()) if os.path.exists(p) else 0;open(p,'w').write(str(n+1));"
                "sys.exit(1 if n==1 else 0)" % counter)
        r = runner.run_test(self.py(code), self.ctx())
        self.assertEqual(r.verdict, NONDET)
        self.assertEqual(self.read(counter), "3", "each run executes exactly once")
        os.unlink(counter)

    def test_failure_is_not_retried(self):
        counter = tempfile.mktemp()
        code = "p=%r;open(p,'a').write('x');raise SystemExit(1)" % counter
        r = runner.run_test(self.py(code), self.ctx(repeat=1))
        self.assertEqual(r.verdict, FAIL)
        self.assertEqual(self.read(counter), "x")
        os.unlink(counter)

    def test_seed_sensitive_needs_different_output_per_seed(self):
        t = self.py("print('constant')", deterministic=True, seed_sensitive=True)
        self.assertEqual(runner.run_test(t, self.ctx(repeat=1)).verdict, FAIL)
        t = self.py("import os;print(os.environ['COAL_TESTKIT_SEED'])", deterministic=True, seed_sensitive=True)
        self.assertEqual(runner.run_test(t, self.ctx(repeat=2)).verdict, PASS)

    def test_volatile_numbers_are_blanked_before_comparing(self):
        code = "import os;print('killed', 1000 + os.getpid() % 97, 'KiB resident')"
        t = self.py(code, deterministic=True, volatile=(r"\d+ KiB resident",))
        self.assertEqual(runner.run_test(t, self.ctx()).verdict, PASS)

    def test_hung_guest_reported_by_the_test_is_a_timeout(self):
        code = "print('dump...'); print('COALTEST-VERDICT: TIMEOUT thr_x: the guest stopped answering (host-side limit)'); raise SystemExit(1)"
        r = runner.run_test(self.py(code), self.ctx(repeat=1))
        self.assertEqual((r.verdict, r.detail), ("TIMEOUT", "thr_x: the guest stopped answering (host-side limit)"))
        r = runner.run_test(self.py("print('COALTEST-VERDICT: TIMEOUT x')"), self.ctx(repeat=1))
        self.assertEqual(r.verdict, PASS, "only a failed run can be a timeout")

    def test_missing_device_skips(self):
        r = runner.run_test(Test("t", "x", cmd=["true"], needs=("vhost-device-vsock-absent",)), self.ctx(1))
        self.assertIn(r.verdict, ("PASS", "SKIP"))      # unknown names are not devices: only known ones can be missing


class Registry(unittest.TestCase):
    def test_every_guest_program_has_a_test(self):
        unused, unknown = suites.orphans()
        self.assertEqual((unused, unknown), ([], []))

    def test_ids_unique_and_costed(self):
        ids = [t.id for s in suites.all_suites() for t in s.tests]
        self.assertEqual(len(ids), len(set(ids)))
        self.assertTrue(all(t.cost_s > 0 for s in suites.all_suites() for t in s.tests))

    def test_junit_is_well_formed(self):
        r = runner.run_test(Test("t", "x", cmd=[sys.executable, "-c", "print('\\x01 <&>'); raise SystemExit(1)"]),
                            runner.Context(suites.REPO, FAKE_BUILD, "/tmp", [1], 1))
        xml.dom.minidom.parseString(report.to_junit([r]))


class BothMachines(unittest.TestCase):
    """The gateway chooses microvm when nobody names a machine, so a test that names none says nothing about pc."""

    def gateway_tests(self, argv):
        return [t for t in cli.select(cli.parse(argv), suites.all_suites()) if t.suite == "fork"]

    def test_the_ci_profile_runs_the_gateway_on_both(self):
        by = {"pc": set(), "microvm": set()}
        for t in self.gateway_tests(["--ci"]):
            if t.name == "machine_types":                       # boots both itself, one of them by the gateway's choice
                continue
            self.assertIn(t.env.get("COAL_MACHINE"), by, "%s does not name its machine" % t.id)
            by[t.env["COAL_MACHINE"]].add((" ".join(t.cmd), t.env.get("COAL_CPUS")))
        self.assertGreaterEqual(len(by["pc"]), 3)
        self.assertEqual(by["pc"], by["microvm"])
        self.assertIn("fork/machine_types", [t.id for t in self.gateway_tests(["--ci"])])

    def test_the_guest_suites_run_on_both(self):
        profiles = {t.guest.profile for t in cli.select(cli.parse(["--ci"]), suites.all_suites()) if t.guest}
        self.assertLessEqual({"virtio", "ide", "microvm"}, profiles)


class Resume(unittest.TestCase):
    """--resume: verdicts of a cut-short run are kept per test and reused only for the same source, build and settings."""

    def run_kit(self, out, *extra):
        env = dict(os.environ, COAL_TESTKIT_SLOT_DIR=os.path.join(out, "slots"))
        return subprocess.run([sys.executable, "-m", "testkit", "--no-record", "--out", out] + list(extra), cwd=os.path.dirname(HERE),
                              capture_output=True, text=True, env=env)

    def test_resume_skips_recorded_tests_and_refuses_a_changed_setting(self):
        out = tempfile.mkdtemp(prefix="resume-test-")
        first = self.run_kit(out, "unit/gateway_frames")
        self.assertEqual(first.returncode, 0, first.stderr)
        self.assertTrue(os.path.exists(os.path.join(out, "done", "unit__gateway_frames.json")))
        again = self.run_kit(out, "--resume", "unit/gateway_frames")
        self.assertIn("resuming: 1 of 1", again.stderr)
        self.assertIn("PASS           unit/gateway_frames", again.stdout)
        other = self.run_kit(out, "--resume", "--repeat", "2", "unit/gateway_frames")
        self.assertEqual(other.returncode, 2)
        self.assertIn("cannot resume", other.stderr)
        plain = self.run_kit(out, "unit/gateway_frames")                 # without --resume the old verdicts are discarded
        self.assertNotIn("resuming", plain.stderr)


class KeepBundle(unittest.TestCase):
    def test_bundle_is_copied_pruned_and_the_diff_kept(self):
        from testkit import repro
        root = tempfile.mkdtemp()
        os.environ["COAL_BUNDLE_DIR"] = root
        saved = repro.KEEP_BUNDLES
        repro.KEEP_BUNDLES = 2
        try:
            test = types.SimpleNamespace(id="distro/coreutils")
            res = types.SimpleNamespace(runs=[types.SimpleNamespace(seed=1)], diff="- a\n+ b", detail="differs")
            for i in range(3):
                b = tempfile.mkdtemp()
                with open(os.path.join(b, "output_run1_seed1.log"), "w") as f:
                    f.write("run %d" % i)
                dest = repro.keep_bundle(b, test, res)
                time.sleep(1.1)
            self.assertTrue(os.path.exists(os.path.join(dest, "diff.txt")))
            self.assertEqual(len(os.listdir(root)), 2)
            os.environ["COAL_BUNDLE_DIR"] = "off"
            self.assertEqual(repro.keep_bundle(b, test, res), "")
        finally:
            repro.KEEP_BUNDLES = saved
            del os.environ["COAL_BUNDLE_DIR"]


@unittest.skipUnless(os.environ.get("COAL_TESTKIT_QEMU_SELFTEST") and os.path.exists("build/testkit/kernel.bin"),
                     "boots QEMU under the admission slot: set COAL_TESTKIT_QEMU_SELFTEST=1 in the repository root")
class RecordRunCannotWedgeTheSlot(unittest.TestCase):
    """A recording of a guest on the ext2 root completes and its replay is byte-identical. The root disk is in guest RAM
    during record/replay: QEMU 8.2's blkreplay hangs a recording at the first disk read."""

    def test_record_and_replay(self):
        qemu.STALL_S = 60.0
        spec = qemu.GuestSpec(argv=os.environ.get("COAL_RR_ARGV", "/usr/bin/hello").split(), budget_s=600,
                              key=qemu.new_key())          # the same in both, as a bundle keeps it
        work = tempfile.mkdtemp()
        rec = qemu.run_guest(spec, "build/testkit/kernel.bin", "build/testkit/disk.img", 1, mode="record",
                             rrfile=os.path.join(work, "rr.bin"), workdir=work, keep=True, wall_s=1500)
        self.assertEqual(rec.verdict, "PASS", rec.detail)
        rp = qemu.run_guest(spec, "build/testkit/kernel.bin", "build/testkit/disk.img", 1, mode="replay",
                            rrfile=os.path.join(work, "rr.bin"), workdir=tempfile.mkdtemp(), wall_s=1500)
        self.assertEqual(rp.verdict, "PASS", rp.detail)
        self.assertEqual(rp.serial, rec.serial)


class AsmIncludeDependencies(unittest.TestCase):
    """An assembly object is rebuilt when a file it %includes changes. NASM's -MD depfile leaves those files out, so the
    CMakeLists names them; without that an old syscall.asm.o (inline BKL release, no kick) survived a rebase and hung SMP boots."""

    def test_generated_rules_name_every_include(self):
        import re
        import shutil

        if not shutil.which("cmake"):
            self.skipTest("no cmake")
        src = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(HERE))), "src", "CoalOS")
        with tempfile.TemporaryDirectory() as d:
            subprocess.run(["cmake", "-S", src, "-B", d], check=True, capture_output=True)
            with open(os.path.join(d, "CMakeFiles", "kernel.dir", "build.make")) as f:
                rules = f.read()
        checked = 0
        for top in ("boot", "kernel"):
            for root, _, files in os.walk(os.path.join(src, top)):
                for name in files:
                    if not name.endswith(".asm") or "/kernel/debug" in root:
                        continue
                    asm = os.path.join(root, name)
                    with open(asm) as f:
                        incs = re.findall(r'^\s*%include\s+"([^"]+)"', f.read(), re.M)
                    for inc in incs:
                        path = next(p for p in (os.path.join(src, "include", inc), os.path.join(src, inc)) if os.path.exists(p))
                        obj = "CMakeFiles/kernel.dir/%s.o" % os.path.relpath(asm, src)
                        self.assertTrue("%s: %s\n" % (obj, path) in rules, "%s does not depend on %s" % (obj, inc))
                        checked += 1
        self.assertGreater(checked, 0)


if __name__ == "__main__":
    unittest.main()
