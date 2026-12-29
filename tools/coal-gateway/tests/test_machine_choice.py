"""Which QEMU machine a VM gets when nobody named one: microvm, unless the configuration or this QEMU needs pc. A stub stands in for QEMU,
no VM starts (real guests on both machines: tools/harness/machine_test.py)."""
import os
import re
import shutil
import sys
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import quiet  # noqa: E402
import test_microvm  # noqa: E402
from coal_gateway import machine as machine_mod, tools  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine  # noqa: E402

HELP = {"new": "microvm-machine options:\n  acpi=<OnOffAuto>       - Enable ACPI\n  pic=<OnOffAuto>\n  pit=<OnOffAuto>\n  rtc=<OnOffAuto>",
        "older format": "microvm-machine.acpi=OnOffAuto (Enable ACPI)\nmicrovm-machine.pic=OnOffAuto\nmicrovm-machine.pit=x\nmicrovm-machine.rtc=x",
        "no acpi switch": "microvm-machine.pic=OnOffAuto\nmicrovm-machine.pit=OnOffAuto\nmicrovm-machine.rtc=OnOffAuto",
        "no microvm": "Supported machines are:\npc                   Standard PC (i440FX + PIIX, 1996)"}


class Choice(test_microvm.StubQemu):
    """The stub QEMU answers -machine microvm,help like the QEMU in self.help."""

    def setUp(self):
        super().setUp()
        del os.environ["COAL_MACHINE"]
        self.answer(HELP["new"])

    def answer(self, text):
        real = os.path.join(self.dir, "qemu-system-x86_64")
        if not os.path.exists(real + ".run"):
            os.rename(real, real + ".run")
        with open(real, "w") as f:
            f.write("#!/bin/sh\ncase \"$*\" in *,help) cat <<'END'\n%s\nEND\nexit 0;; esac\nexec %s.run \"$@\"\n" % (text, real))
        os.chmod(real, 0o755)

    def kind(self, m=None, **kw):
        """The machine type of a boot, read from QEMU's arguments."""
        m, argv = self.started(m, **kw)
        kind = "microvm" if "microvm," in " ".join(argv) else "pc"
        self.assertEqual(m.machine_type, kind)
        return kind

    def test_microvm_when_nothing_needs_more(self):
        for env in ({}, {"COAL_MACHINE": ""}, {"COAL_NET": "restricted"}, {"COAL_VIRTIO": "blk"}, {"COAL_VIRTIO": "blk,console"}, {"COAL_QEMU_ARGS": "-s -S"},
                    {"COAL_QEMU_ARGS": "-accel tcg,thread=single -icount shift=6"}):
            with self.subTest(env=env), mock.patch.dict(os.environ, env):
                self.assertEqual(self.kind(), "microvm")

    def test_pc_when_the_configuration_needs_it(self):
        for env, why in (({"COAL_NET": "open"}, "network card"), ({"COAL_NIC": "user,model=e1000"}, "network card"), ({"COAL_VIRTIO": "port"}, "disk"),
                         ({"COAL_VIRTIO": "blk,port,rng"}, "rng"), ({"COAL_VIRTIO": "blk,vsock=7"}, "vsock"), ({"COAL_QEMU_ARGS": "-cdrom x.iso"}, "-cdrom"),
                         ({"COAL_QEMU_ARGS": "-s -device ich9-ahci"}, "-device")):
            with self.subTest(env=env), mock.patch.dict(os.environ, env):
                self.assertEqual(self.kind(), "pc")
                self.assertIn(why, machine_mod.why_not_microvm(Machine().virtio))

    def test_the_machine_asked_for_is_the_one_that_boots(self):
        with mock.patch.object(machine_mod, "has_microvm", side_effect=AssertionError("nothing to find out")):
            with mock.patch.dict(os.environ, {"COAL_MACHINE": "pc"}):
                self.assertEqual(self.kind(), "pc")
            with mock.patch.dict(os.environ, {"COAL_MACHINE": "microvm", "COAL_QEMU_ARGS": "-device virtio-rng-device"}):
                self.assertEqual(self.kind(), "microvm")

    def test_a_qemu_without_the_machine_gives_pc(self):
        for name, kind in (("new", "microvm"), ("older format", "microvm"), ("no acpi switch", "pc"), ("no microvm", "pc")):
            with self.subTest(name):
                self.answer(HELP[name])
                self.assertEqual(self.kind(), kind)

    def test_the_real_qemu_is_understood(self):
        for name in ("qemu-system-x86_64", machine_mod.SMALL_QEMU):
            qemu = shutil.which(name, path="/usr/bin:/usr/local/bin")
            if qemu:
                with open(qemu, "rb") as f:
                    self.assertEqual(machine_mod.has_microvm(qemu), b"microvm-machine" in f.read(), qemu)
        self.assertFalse(machine_mod.has_microvm("/nonexistent/qemu"))

    def boot(self, m, **args):
        return tools.coal_boot(tools.Call(m, "r"), args)

    def test_a_screen_is_asked_for_at_boot(self):
        m = Machine()
        with self.assertRaisesRegex(ToolError, "exited"):
            self.boot(m, screen=True)
        self.assertEqual(m.machine_type, "pc")
        m.need_console()
        self.assertIn("screen", tools.BY_NAME["coal_boot"].props)
        with mock.patch.dict(os.environ, {"COAL_MACHINE": "microvm"}), self.assertRaisesRegex(ToolError, "COAL_MACHINE=pc"):
            self.boot(Machine(), screen=True)

    def test_a_vm_without_a_screen_says_how_to_get_one(self):
        m, _ = self.started()
        for call in (m.screen, lambda: tools.coal_keys(tools.Call(m, "r"), {"text": "x"})):
            with self.assertRaisesRegex(ToolError, "coal_shutdown, then coal_boot with screen=true.*files stay"):
                call()
        m.forkable = True
        with self.assertRaisesRegex(ToolError, "screen=true.*disk changes are lost"):
            m.screen()
        with mock.patch.dict(os.environ, {"COAL_MACHINE": "microvm"}), self.assertRaisesRegex(ToolError, "COAL_MACHINE=pc"):
            m.screen()
        with mock.patch.object(m, "running", lambda: True), self.assertRaisesRegex(ToolError, "coal_shutdown, then coal_boot"):
            self.boot(m, screen=True)                                    # not "already running": it runs without one

    def test_the_tools_that_need_a_screen_say_so(self):
        for name in ("coal_screen", "coal_keys"):
            self.assertIn("coal_boot screen=true", re.sub(r"\s+", " ", tools.BY_NAME[name].description))

    def test_a_disk_restore_boots_with_the_screen_the_vm_had(self):
        for screen, kind in ((True, "pc"), (False, "microvm")):
            m = Machine()
            os.makedirs(m.snap_dir, exist_ok=True)
            shutil.copy(m.images()[1], m._snap_path("s"))
            self.started(m, screen=screen)
            with mock.patch.object(m, "running", side_effect=[True] + [False] * 50), self.assertRaisesRegex(ToolError, "exited"):
                m.restore("s")
            self.assertEqual(m.machine_type, kind)


if __name__ == "__main__":
    quiet.main()
