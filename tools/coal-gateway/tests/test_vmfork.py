"""vmfork host-side helpers that need no QEMU: the sweep of abandoned work directories, and the LD_PRELOAD shim."""
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import vmfork  # noqa: E402


class Sweep(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="vmfork-test-")

    def tearDown(self):
        subprocess.run(["rm", "-rf", self.root])

    @staticmethod
    def write(path, text):
        with open(path, "w") as f:
            f.write(text)

    def make(self, name, owner=None, age=0):
        d = os.path.join(self.root, name)
        os.mkdir(d)
        self.write(os.path.join(d, "ram"), "x")
        if owner is not None:
            self.write(os.path.join(d, vmfork.OWNER), owner)
        if age:
            t = time.time() - age
            os.utime(d, (t, t))
        return d

    def test_directory_of_a_dead_gateway_is_removed_and_a_live_one_kept(self):
        p = subprocess.Popen(["sleep", "0"])
        p.wait()
        dead = self.make("coal-mcp-dead", "%d %s\n" % (p.pid, "1"))
        live = self.make("coal-mcp-live", "%d %s\n" % (os.getpid(), vmfork._starttime(os.getpid())))
        reused = self.make("coal-fork1-reused", "%d %s\n" % (os.getpid(), "1"))      # same pid, different process
        other = self.make("unrelated", "1 1\n")
        self.assertEqual(vmfork.sweep_stale(self.root), 2)
        self.assertFalse(os.path.exists(dead))
        self.assertFalse(os.path.exists(reused))
        self.assertTrue(os.path.exists(live))
        self.assertTrue(os.path.exists(other))

    def test_a_directory_without_a_stamp_gets_ten_minutes(self):
        fresh = self.make("coal-mcp-fresh")
        old = self.make("coal-mcp-old", age=3600)
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertTrue(os.path.exists(fresh))
        self.assertFalse(os.path.exists(old))

    def test_a_qemu_left_running_from_it_is_killed(self):
        d = self.make("coal-fork2-orphan", "999999999 1\n")
        p = subprocess.Popen([sys.executable, "-c", "import time; time.sleep(300)", d])    # the work directory is in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        end = time.monotonic() + 10
        while time.monotonic() < end:
            with open("/proc/%d/cmdline" % p.pid, "rb") as f:
                if d.encode() in f.read():
                    break
            time.sleep(0.01)                                      # until the new process has exec'd
        self.assertEqual(vmfork.sweep_stale(self.root), 1)
        self.assertEqual(p.wait(timeout=5), -9)

    def test_a_pid_that_is_not_ours_is_not_killed(self):
        d = self.make("coal-fork3-stale", "999999999 1\n")
        p = subprocess.Popen(["sleep", "300"])                   # unrelated: no work directory in its command line
        self.write(os.path.join(d, "qemu.pid"), "%d\n" % p.pid)
        vmfork.sweep_stale(self.root)
        self.assertIsNone(p.poll())
        p.kill()
        p.wait()


class Child(unittest.TestCase):
    def test_a_child_that_does_not_load_is_ended(self):
        d = tempfile.mkdtemp(prefix="coal-child-")
        self.addCleanup(shutil.rmtree, d, True)
        proc = subprocess.Popen(["sleep", "300"])
        self.addCleanup(proc.wait)
        self.addCleanup(proc.kill)
        child = mock.Mock(proc=proc, workdir=d, children={}, keep_dirs=[])
        with mock.patch.multiple(vmfork, spawn_child=lambda *a: child, load_child=mock.Mock(side_effect=vmfork.ToolError("no state"))):
            with self.assertRaisesRegex(vmfork.ToolError, "no state"):
                vmfork.start_child(None, None, 0)
        self.assertIsNotNone(proc.returncode, "its QEMU still runs")
        self.assertFalse(os.path.exists(d), "its memory and disk are still there")


class Uris(unittest.TestCase):
    def test_paths_in_a_migration_uri_are_quoted(self):
        """QEMU gives them to a shell, and the build directory is part of them."""
        d = tempfile.mkdtemp(prefix="coal it's $(touch x) ")
        self.addCleanup(shutil.rmtree, d, True)
        for n in ("qmp.sock", "com2.sock"):
            open(os.path.join(d, n), "w").close()
        uris = []

        def cmd(name, **kw):
            if "uri" in kw:
                uris.append(kw["uri"])
            return {"status": "completed"}
        vm = mock.Mock(forkable=True, workdir=d, disk_file="d", memory_mb=1, link_file="com2.sock", fork_t0=0, ram_private=True)
        with mock.patch.object(vmfork, "Qmp", lambda path: mock.Mock(cmd=cmd)), mock.patch.object(vmfork, "AgentClient"), \
                mock.patch("coal_gateway.machine.holds_back"):
            frozen = vmfork.freeze(vm, "t")
            vmfork.load_child(frozen, vm)
        self.assertEqual([shlex.split(u[len("exec:"):]) for u in uris], [["cat", ">", frozen.state], ["cat", frozen.state]])


HOLES = """
import ctypes, time, os
c = ctypes.CDLL(None)
c.malloc.restype = ctypes.c_void_p
c.free.argtypes = [ctypes.c_void_p]
def anon():
    with open("/proc/self/smaps_rollup") as f:
        return next(int(l.split()[1]) for l in f if l.startswith("Anonymous:"))
blocks = []
for i in range(400):                                    # 20 MiB in blocks below the mmap threshold, a small one between any two
    p = c.malloc(50000); ctypes.memset(p, 1, 50000); blocks.append(p); c.malloc(64)
for p in blocks:
    c.free(p)
before = anon()
time.sleep(1.5)
print(before, anon(), os.environ.get("COAL_TRIM_MS"))
"""


@unittest.skipUnless(shutil.which("gcc"), "needs gcc")
class Shim(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-shim-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        patch = mock.patch.dict(os.environ, {"XDG_CACHE_HOME": self.dir})
        patch.start()
        self.addCleanup(patch.stop)

    def run_holes(self, **env):
        out = subprocess.run([sys.executable, "-c", HOLES], env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), **env),
                             capture_output=True, text=True, timeout=60)
        self.assertEqual(out.stderr, "")
        before, after, seen = out.stdout.split()
        return int(before) - int(after), seen

    def test_trims_the_heap_once_when_asked(self):
        freed, seen = self.run_holes(COAL_TRIM_MS="1000")
        self.assertGreater(freed, 15 << 10)
        self.assertEqual(seen, "None", "the programs QEMU starts would trim too")
        self.assertLess(abs(self.run_holes()[0]), 1 << 10)

    def test_which_qemu_gets_it(self):
        self.assertIsNone(vmfork.shim_env("/usr/bin/qemu-system-x86_64"))
        env = vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/dev/shm/x/ram")
        self.assertEqual((env["COAL_PRIVATE_MAP"], "COAL_TRIM_MS" in env), ("/dev/shm/x/ram", False))
        env = vmfork.shim_env("/usr/bin/qemu-system-x86_64-microvm")
        self.assertEqual(("COAL_PRIVATE_MAP" in env, "COAL_TRIM_MS" in env), (False, True))

    def test_without_a_compiler(self):
        with mock.patch.object(vmfork.shutil, "which", lambda name: None):
            self.assertIsNone(vmfork.shim_env("/usr/bin/qemu-system-x86_64-microvm"))       # boots, only without the trim
            with self.assertRaises(vmfork.ToolError):
                vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/ram")
            for old in ("private_map.so", "qemu_shim_2.so", "qemu_shim_4.so"):        # these let a copy punch holes into the RAM file the others read
                open(os.path.join(self.dir, "coal-gateway", old), "w").close()
            with self.assertRaises(vmfork.ToolError):
                vmfork.shim_env("/usr/bin/qemu-system-x86_64", "/ram")

    def test_no_holes_in_the_file_others_read(self):
        code = """import ctypes, os, sys
libc = ctypes.CDLL(None, use_errno=True)
for name in ("fallocate64", "fallocate"):
    fd = os.open(sys.argv[1], os.O_RDWR)
    f = getattr(libc, name)
    f.argtypes = [ctypes.c_int, ctypes.c_int, ctypes.c_int64, ctypes.c_int64]
    print(f(fd, 3, 0, 65536), os.pread(fd, 1, 0) == b"x")             # PUNCH_HOLE | KEEP_SIZE
"""
        ram, other = os.path.join(self.dir, "ram"), os.path.join(self.dir, "other")
        for path, whole in ((ram, "True"), (other, "False")):
            with open(path, "wb") as f:
                f.write(b"x" * 65536)
            out = subprocess.run([sys.executable, "-c", code, path], capture_output=True, text=True, timeout=60,
                                 env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram))
            self.assertEqual(out.stdout.split(), ["0", whole, "0", whole], out.stderr)

    def writer(self, path, **env):
        """A program that maps `path` shared, as QEMU does its RAM file, writes to it and waits."""
        code = "import mmap, os, sys; m = mmap.mmap(os.open(sys.argv[1], os.O_RDWR), 65536); m[0:3] = b'new'; print(1, flush=True); sys.stdin.read()"
        p = subprocess.Popen([sys.executable, "-c", code, path], stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                             env=dict(os.environ, **env))
        self.addCleanup(p.wait)
        self.addCleanup(p.stdin.close)
        self.addCleanup(p.stdout.close)
        self.assertEqual(p.stdout.readline(), b"1\n")
        return p.pid

    def ram_behind_a_link(self):
        os.mkdir(os.path.join(self.dir, "real"))
        os.symlink("real", os.path.join(self.dir, "link"))
        ram = os.path.join(self.dir, "link", "ram")
        with open(ram, "wb") as f:
            f.write(b"x" * 65536)
        return ram

    def test_the_file_is_private_also_when_its_path_has_a_link(self):
        ram = self.ram_behind_a_link()
        pid = self.writer(ram, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram)
        with open(ram, "rb") as f:
            self.assertEqual(f.read(3), b"xxx", "the program wrote into the file that others read")
        vmfork.check_private(pid, ram)

    def test_a_vm_without_the_shim_is_refused(self):
        ram = self.ram_behind_a_link()
        pid = self.writer(ram, LD_PRELOAD="/no such/shim.so", COAL_PRIVATE_MAP=ram)
        with self.assertRaisesRegex(vmfork.ToolError, "does not map .* copy-on-write.*XDG_CACHE_HOME"):
            vmfork.check_private(pid, ram)
        with self.assertRaisesRegex(vmfork.ToolError, "does not map"):              # one that does not map it at all
            vmfork.check_private(os.getpid(), ram)

    def test_a_file_of_another_device_with_the_same_number_is_not_the_memory(self):
        vmfork.shim_path()                                       # built before open() is replaced: the message names it
        ram = self.ram_behind_a_link()
        st = os.stat(ram)
        dev, other = "%02x:%02x" % (os.major(st.st_dev), os.minor(st.st_dev)), "00:0f"
        line = "7f00-7f01 rw-%s 00000000 %s %d %s\n"
        good = line % ("p", dev, st.st_ino, "/x") + line % ("s", other, st.st_ino, "anon_inode:kvm-vcpu:0")
        for maps, fine in ((good, True), (good + line % ("s", dev, st.st_ino, "/x"), False), (line % ("s", other, 1, os.path.realpath(ram)), False),
                           (line % ("p", other, 1, os.path.realpath(ram)), True)):
            with mock.patch("builtins.open", mock.mock_open(read_data=maps)), self.subTest(maps=maps):
                if fine:
                    vmfork.check_private(1, ram)
                else:
                    with self.assertRaisesRegex(vmfork.ToolError, "does not map"):
                        vmfork.check_private(1, ram)

    def test_a_child_is_checked_before_it_gets_its_state(self):
        ram, said = self.ram_behind_a_link(), []
        proc = mock.Mock(pid=self.writer(ram), poll=lambda: None)
        child = mock.Mock(workdir=self.dir, link_file="link", proc=proc, fork_t0=0)
        open(os.path.join(self.dir, "qmp.sock"), "w").close()
        qmp = mock.Mock(cmd=lambda name, **kw: said.append(name))
        with mock.patch.object(vmfork, "Qmp", lambda path: qmp), self.assertRaisesRegex(vmfork.ToolError, "does not map"):
            vmfork.load_child(vmfork.Frozen("state", ram, "disk", True, 1, self.dir), child)
        self.assertEqual(said, [])

    def test_a_hole_in_the_file_costs_one_page_not_two(self):
        code = """import ctypes, mmap, os, re, sys
MB = 1 << 20
libc = ctypes.CDLL(None, use_errno=True)
libc.mmap.restype = ctypes.c_void_p
libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int64]
libc.madvise.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int]
fd = os.open(sys.argv[1], os.O_RDWR)
os.lseek(fd, 5, 0)
for off in (0, 3 * MB):                                 # the file: 1 MiB of a, a hole, 1 MiB of b at 8, a hole to 32
    size = 32 * MB - off
    p = libc.mmap(None, size, 3, mmap.MAP_SHARED, fd, off)
    m = (ctypes.c_char * size).from_address(p)
    whole = m.raw == open(sys.argv[1], "rb").read()[off:]
    print("same", whole, os.lseek(fd, 0, 1) == 5)
    print("huge", libc.madvise(p, size, 14), any("hg" in l for l in open("/proc/self/smaps") if l.startswith("VmFlags")))
    ctypes.memset(p, 0x7a, size)
    print("written", m.raw == b"z" * size)
    print("dropped", libc.madvise(p, size, 4), m.raw == open(sys.argv[1], "rb").read()[off:])      # MADV_DONTNEED, as for freed pages
"""
        ram = os.path.join("/dev/shm" if os.path.isdir("/dev/shm") else self.dir, "coal-shim-ram-%d" % os.getpid())
        self.addCleanup(os.unlink, ram)
        with open(ram, "wb") as f:
            f.write(b"a" * (1 << 20))
            f.seek(8 << 20)
            f.write(b"b" * (1 << 20))
            f.truncate(32 << 20)
        out = subprocess.run([sys.executable, "-c", code, ram], capture_output=True, text=True, timeout=60,
                             env=dict(os.environ, LD_PRELOAD=vmfork.shim_path(), COAL_PRIVATE_MAP=ram))
        self.assertEqual(out.stdout.splitlines(), ["same True True", "huge 0 False", "written True", "dropped 0 True"] * 2, out.stderr)
        self.assertEqual(os.stat(ram).st_blocks * 512, 2 << 20, "the holes of the file the others read were filled")


if __name__ == "__main__":
    unittest.main()
