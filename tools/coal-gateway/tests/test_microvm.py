"""COAL_MACHINE=microvm: which QEMU program and arguments a configuration gets. A stub stands in for QEMU; no VM starts.
SmallProgram runs the real qemu-system-x86_64-microvm, without a guest."""
import json
import os
import shutil
import stat
import struct
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import machine as machine_mod, tools  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine  # noqa: E402

STUB = """#!%s
import json, os, re, resource, sys
json.dump(sys.argv, open(%r, "w"))
json.dump([dict(os.environ), resource.getrlimit(resource.RLIMIT_CORE)], open(%r, "w"))
json.dump([re.findall(r"THP_enabled:\\s*(\\d)", open("/proc/self/status").read()), os.environ.get("LD_PRELOAD"), os.environ.get("COAL_TRIM_MS")], open(%r, "w"))
sys.exit(3)
"""


def pvh_kernel():
    """The smallest file -kernel takes: an ELF64 with one page to load at 1 MiB and the Xen note that names the PVH entry."""
    note = struct.pack("<III4sI", 4, 4, 18, b"Xen\0", 0x100000)
    head = b"\x7fELF\2\1\1" + bytes(9) + struct.pack("<HHIQQQIHHHHHH", 2, 62, 1, 0x100000, 64, 0, 0, 64, 56, 2, 0, 0, 0)
    load = struct.pack("<IIQQQQQQ", 1, 5, 0x1000, 0x100000, 0x100000, 0x1000, 0x1000, 0x1000)
    pnote = struct.pack("<IIQQQQQQ", 4, 4, 0x200, 0, 0, len(note), len(note), 4)
    return ((head + load + pnote).ljust(0x200, b"\0") + note).ljust(0x1000, b"\0") + b"\xf4" * 0x1000


class StubQemu(unittest.TestCase):
    """A build directory and a PATH with the stub in it."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-microvm-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        self.argv = os.path.join(self.dir, "argv")
        for n in ("kernel.bin", "kernel.iso", "disk.img"):
            with open(os.path.join(self.dir, n), "wb") as f:
                f.write(b"\0" * 512)
        self.stub("qemu-system-x86_64")
        env = dict(PATH=self.dir + ":/usr/bin:/bin", HOME=self.dir, COAL_PREBUILT="1", COAL_BUILD_DIR=self.dir, COAL_ACCEL="tcg",
                   COAL_MACHINE="microvm")
        free = type("NoSlot", (), {"release": staticmethod(lambda: None)})()
        for patch in (mock.patch.dict(os.environ, env, clear=True), mock.patch.object(machine_mod.slots, "acquire", lambda label="": free)):
            patch.start()
            self.addCleanup(patch.stop)

    def stub(self, name):
        path = os.path.join(self.dir, name)
        with open(path, "w") as f:
            f.write(STUB % (sys.executable, self.argv, self.argv + ".env", self.argv + ".state"))
        os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)

    def started(self, m=None, **kw):
        """(machine, QEMU's arguments) of a boot: the stub QEMU notes them and exits."""
        m = m or Machine()
        for old in (self.argv, self.argv + ".state"):
            if os.path.exists(old):
                os.unlink(old)
        with self.assertRaises(ToolError) as e:
            m.boot(timeout=5, **kw)
        self.assertIn("exited", str(e.exception))
        with open(self.argv) as f:
            return m, json.load(f)


class Microvm(StubQemu):
    def test_no_pc_devices(self):
        m, argv = self.started()
        text = " ".join(argv)
        self.assertIn("-machine microvm,acpi=off,", text)
        self.assertIn("-nodefaults", argv)
        self.assertIn("-nic none", text)
        self.assertNotRegex(text, r"-pci|e1000|cdrom")
        self.assertIn("virtio-blk-device,drive=root", argv)
        self.assertIn("isa-serial,chardev=com2,index=1", argv)                   # agentd's second way out
        self.assertTrue(m.microvm)

    def test_com2_exists_on_every_link(self):
        """The machine ignores a second -serial without a word: an agentd told to use COM2 would never answer."""
        for virtio in ("blk", "blk,port", "blk,console"):
            m, argv = self.started(Machine(virtio=virtio))
            self.assertTrue(m.microvm)
            self.assertEqual(argv.count("-serial"), 1, virtio)
            self.assertIn("isa-serial,chardev=com2,index=1", argv, virtio)

    def test_pc_on_request(self):
        os.environ["COAL_MACHINE"] = "pc"
        m, argv = self.started()
        self.assertNotIn("microvm,", " ".join(argv))
        self.assertIn("virtio-blk-pci,drive=root,disable-legacy=on", argv)
        self.assertFalse(m.microvm)

    def test_what_needs_pci_boots_on_pc_and_says_so(self):
        for env, virtio in (({"COAL_NET": "open"}, None), ({"COAL_NIC": "none"}, None), ({}, "blk,port,vsock"), ({}, "blk,port,rng"), ({}, "port")):
            with self.subTest(env=env, virtio=virtio), mock.patch.dict(os.environ, env):
                m = Machine(virtio=virtio)
                self.assertTrue(machine_mod.why_not_microvm(m.virtio))
                _, argv = self.started(m)
                self.assertNotIn("microvm,", " ".join(argv))

    def test_qemu_does_not_get_the_gateways_secrets(self):
        for name in ("qemu-system-x86_64", "qemu-system-x86_64-microvm"):          # without and with the shim's variables
            with mock.patch.dict(os.environ, {"CANARY_API_KEY": "1", "TMPDIR": self.dir}), \
                    mock.patch.object(machine_mod, "qemu_binary", lambda micro, kvm, n=name: os.path.join(self.dir, n)):
                self.stub(name)
                self.started()
            with open(self.argv + ".env") as f:
                env, core = json.load(f)
            self.assertNotIn("CANARY_API_KEY", env)
            self.assertEqual((env["PATH"], env["HOME"], env["TMPDIR"], core), (os.environ["PATH"], self.dir, self.dir, [0, 0]))

    def test_the_disk_format_is_never_guessed(self):
        """The guest writes the disk: a header it left there must not turn the raw image into one that names other files."""
        for virtio in ("", "port", "blk,port"):
            _, argv = self.started(Machine(virtio=virtio))
            self.assertNotIn("-hda", argv)
            drives = [a for a in argv if a.startswith("file=%s/disk.img," % self.dir)]
            self.assertEqual([",format=raw" in d for d in drives], [True], virtio)

    def test_the_small_program_only_under_kvm(self):
        self.stub("qemu-system-x86_64-microvm")
        with mock.patch.object(machine_mod, "kvm_usable", lambda: True):
            os.environ["COAL_ACCEL"] = "kvm"
            _, argv = self.started()
            self.assertEqual(os.path.basename(argv[0]), "qemu-system-x86_64-microvm")
            with open(self.argv + ".state") as f:
                self.assertIn("qemu_shim", json.load(f)[1])                      # it does not trim its heap by itself
            os.environ["COAL_MACHINE"] = "pc"
            _, argv = self.started()
            self.assertEqual(os.path.basename(argv[0]), "qemu-system-x86_64")
            with open(self.argv + ".state") as f:
                self.assertIsNone(json.load(f)[1])
        os.environ.update(COAL_ACCEL="tcg", COAL_MACHINE="microvm")
        _, argv = self.started()
        self.assertEqual(os.path.basename(argv[0]), "qemu-system-x86_64")

    def test_no_console_to_look_at_or_type_on(self):
        m, _ = self.started()
        with self.assertRaisesRegex(ToolError, "coal_kernel_log"):
            m.screen()
        with self.assertRaisesRegex(ToolError, "coal_kernel_log"):
            tools.coal_keys(tools.Call(m, "r"), {"text": "x"})

    def test_no_huge_pages_for_a_vm_with_its_ram_in_a_file(self):
        if "THP_enabled" not in open("/proc/self/status").read():
            self.skipTest("this kernel does not show THP_enabled")
        self.stub("qemu-system-x86_64-microvm")
        for accel, forkable, want in (("kvm", True, ["0"]), ("kvm", False, ["1"]), ("tcg", True, ["1"])):
            with self.subTest(accel=accel, forkable=forkable), mock.patch.dict(os.environ, {"COAL_ACCEL": accel}), \
                    mock.patch.object(machine_mod, "kvm_usable", lambda: True), \
                    mock.patch.object(machine_mod.vmfork, "make_overlay", lambda base, top: top):
                self.started(forkable=forkable)
                with open(self.argv + ".state") as f:
                    self.assertEqual(json.load(f)[0], want)

    def test_an_unknown_machine_is_an_error(self):
        os.environ["COAL_MACHINE"] = "q36"
        with self.assertRaisesRegex(ToolError, "COAL_MACHINE"):
            Machine().boot(timeout=5)


@unittest.skipUnless(shutil.which("qemu-system-x86_64-microvm") and shutil.which("qemu-img"), "needs qemu-system-x86_64-microvm and qemu-img")
class SmallProgram(unittest.TestCase):
    """The real qemu-system-x86_64-microvm. It runs guests only under KVM, but with -accel qtest it takes the gateway's command
    line, makes every device and does what a fork does to a VM: no guest code runs, so agentd is a stand-in."""

    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="coal-small-")
        self.addCleanup(shutil.rmtree, self.dir, True)
        with open(os.path.join(self.dir, "kernel.bin"), "wb") as f:
            f.write(pvh_kernel())
        with open(os.path.join(self.dir, "disk.img"), "wb") as f:
            f.truncate(1 << 20)
        env = {"COAL_PREBUILT": "1", "COAL_BUILD_DIR": self.dir, "COAL_MACHINE": "microvm", "COAL_TIMEOUT_SCALE": "1"}
        small = shutil.which("qemu-system-x86_64-microvm")
        for patch in (mock.patch.dict(os.environ, env), mock.patch.object(machine_mod, "accel_args", lambda: ["-accel", "qtest"]),
                      mock.patch.object(machine_mod, "qemu_binary", lambda *a: small),
                      mock.patch.object(machine_mod, "wait_any_ready", lambda *a: None)):               # no guest: nobody will answer
            patch.start()
            self.addCleanup(patch.stop)
        for k in ("COAL_VIRTIO", "COAL_NET", "COAL_NIC", "COAL_QEMU_ARGS"):
            os.environ.pop(k, None)

    def test_takes_the_command_line_and_forks_the_state(self):
        vmfork = machine_mod.vmfork
        m, kid = Machine(), None
        try:
            with self.assertRaisesRegex(ToolError, "running but agentd did not answer"):        # nothing executes: expected
                m.boot(forkable=True, memory_mb=64, timeout=1)
            self.assertTrue(m.running(), m.qemu_fate())
            with open(os.path.join(m.workdir, "ram"), "r+b") as f:                              # as if the guest had written it
                f.seek(32 << 20)
                f.write(b"parent")
            m.agent = mock.Mock()
            frozen = vmfork.freeze(m, "t", keep_running=True)
            self.assertGreater(os.path.getsize(frozen.state), 1000)
            kid = vmfork.start_child(m, frozen, 1)
            self.assertTrue(kid.running(), kid.qemu_fate())
            with open("/proc/%d/smaps" % kid.proc.pid) as f:
                ram = [l.split()[1] for l in f if l.rstrip().endswith(os.path.basename(frozen.ram))]
            self.assertTrue(ram and all(p.endswith("p") for p in ram), "the copy must map the RAM privately: %s" % ram)
            text = kid._monitor("xp /6cb 0x2000000")
            self.assertEqual("".join(c for c in text.split("0000000002000000:")[1] if c.isalpha()), "parent")
            self.assertTrue(m.running())
        finally:
            if kid:
                vmfork._kill(kid)
            m.shutdown()


if __name__ == "__main__":
    unittest.main()
