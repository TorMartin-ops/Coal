"""COAL_MACHINE=microvm: which QEMU program and arguments a configuration gets. A stub stands in for QEMU; no VM starts."""
import json
import os
import shutil
import stat
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
from coal_gateway import machine as machine_mod, tools  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine  # noqa: E402

STUB = """#!%s
import json, os, re, sys
json.dump(sys.argv, open(%r, "w"))
json.dump([re.findall(r"THP_enabled:\\s*(\\d)", open("/proc/self/status").read()), os.environ.get("LD_PRELOAD"), os.environ.get("COAL_TRIM_MS")], open(%r, "w"))
sys.exit(3)
"""


class Microvm(unittest.TestCase):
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
            f.write(STUB % (sys.executable, self.argv, self.argv + ".state"))
        os.chmod(path, os.stat(path).st_mode | stat.S_IXUSR)

    def started(self, m=None, **kw):
        """(machine, QEMU's arguments) of a boot: the stub QEMU notes them and exits."""
        m = m or Machine()
        with self.assertRaises(ToolError) as e:
            m.boot(timeout=5, **kw)
        self.assertIn("exited", str(e.exception))
        with open(self.argv) as f:
            return m, json.load(f)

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

    def test_the_default_stays_pc(self):
        del os.environ["COAL_MACHINE"]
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

    def test_the_small_program_only_under_kvm(self):
        self.stub("qemu-system-x86_64-microvm")
        with mock.patch.object(machine_mod, "kvm_usable", lambda: True):
            os.environ["COAL_ACCEL"] = "kvm"
            _, argv = self.started()
            self.assertEqual(os.path.basename(argv[0]), "qemu-system-x86_64-microvm")
            os.environ["COAL_MACHINE"] = "pc"
            _, argv = self.started()
            self.assertEqual(os.path.basename(argv[0]), "qemu-system-x86_64")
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
        for forkable, want in ((True, ["0"]), (False, ["1"])):
            with self.subTest(forkable=forkable), mock.patch.object(machine_mod.vmfork, "make_overlay", lambda base, top: top):
                self.started(forkable=forkable)
                with open(self.argv + ".state") as f:
                    self.assertEqual(json.load(f)[0], want)

    def test_an_unknown_machine_is_an_error(self):
        os.environ["COAL_MACHINE"] = "q36"
        with self.assertRaisesRegex(ToolError, "COAL_MACHINE"):
            Machine().boot(timeout=5)


if __name__ == "__main__":
    unittest.main()
