"""What a gateway runs to restore a VM snapshot: its own program, paths and network policy, whatever the snapshot's command line says.
A stub stands in for QEMU; no VM starts (a real restore: tools/harness/fork_test.py)."""
import json
import os
import shutil
import sys
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
sys.path.insert(0, HERE)
import quiet  # noqa: E402,F401
import test_microvm  # noqa: E402
from coal_gateway import machine as machine_mod, vmfork  # noqa: E402
from coal_gateway.errors import ToolError  # noqa: E402
from coal_gateway.machine import Machine  # noqa: E402

RESTRICTED = "user,model=e1000,restrict=on"


class RestoreCommand(test_microvm.StubQemu):
    def taken(self, virtio=None, **env):
        """meta.json's part of a snapshot taken by a gateway with `env`."""
        with mock.patch.dict(os.environ, env), mock.patch.object(vmfork, "make_overlay", lambda base, top: top):
            m, _ = self.started(Machine(virtio=virtio), forkable=True)
            m.stderr_thread.join(5)
            m.proc.stderr.close()
            shutil.rmtree(m.workdir)
        return {"cmd": m.qemu_cmd, "workdir": m.workdir}

    def restored(self, meta, **env):
        with mock.patch.dict(os.environ, env):
            return vmfork.stored_command(meta, self.dir)

    def test_every_configuration_comes_back_as_it_was(self):
        pc = {"COAL_MACHINE": "pc"}
        for env, virtio in ((pc, None), (pc, "blk"), (pc, "blk,console"), (pc, "blk,port,console"), (pc, "blk,port,rng,vsock=7"), ({}, None),
                            ({}, "blk,console"), ({}, "blk"), ({"COAL_FREE_PAGES": "0"}, None), ({"COAL_FREE_PAGES": "200"}, None),
                            ({"COAL_QEMU_ARGS": "-device virtio-rng-pci -name x"}, None), (dict(pc, COAL_NIC="none"), None), (dict(pc, COAL_CPUS="2"), None)):
            with self.subTest(env=env, virtio=virtio), mock.patch.object(os, "sched_getaffinity", lambda pid: {0, 1}):
                meta = self.taken(virtio, **env)
                want = [a.replace(meta["workdir"], vmfork.WD).replace("top0.qcow2", "disk.qcow2") for a in meta["cmd"]]
                self.assertEqual(self.restored(meta, **env), want)

    def test_the_network_policy_is_the_present_one(self):
        meta = self.taken(COAL_MACHINE="pc", COAL_NET="open")
        self.assertIn("user,model=e1000", meta["cmd"])
        for env, nic in (({}, RESTRICTED), ({"COAL_NET": "open"}, "user,model=e1000")):
            cmd = self.restored(meta, **env)
            self.assertEqual(cmd[cmd.index("-nic") + 1], nic)
        with self.assertRaisesRegex(ToolError, "network card .*COAL_NIC"):
            self.restored(meta, COAL_NIC="none")
        meta = self.taken()                                       # a microvm has no card, and gets none
        self.assertIn("none", self.restored(meta, COAL_NET="open"))

    def test_a_command_without_a_network_argument_is_refused(self):
        """QEMU gives a pc without -nic a card on an unrestricted network."""
        for machine in ("pc", "microvm"):
            for times in (0, 2):
                meta = self.taken(COAL_MACHINE=machine)
                at = meta["cmd"].index("-nic")
                meta["cmd"][at:at + 2] = meta["cmd"][at:at + 2] * times
                with self.subTest(machine=machine, times=times), self.assertRaisesRegex(ToolError, "has %d -nic arguments" % times):
                    self.restored(meta)

    def test_the_program_and_the_kernel_are_the_gateways(self):
        meta = self.taken()
        meta["cmd"][0] = "/bin/false"
        meta["cmd"][meta["cmd"].index("-kernel") + 1] = "/etc/passwd"
        cmd = self.restored(meta)
        self.assertEqual(cmd[0], os.path.join(self.dir, "qemu-system-x86_64"))
        self.assertEqual(cmd[cmd.index("-kernel") + 1], os.path.join(self.dir, "kernel.bin"))

    def test_other_arguments_are_refused(self):
        for more in (["-drive", "file=/etc/passwd,format=raw"], ["-virtfs", "local,path=/,mount_tag=x"], ["-monitor", "tcp::1"], ["-chardev"],
                     ["-serial", "unix:%s/../x/com2.sock,server=on,wait=off"], ["-device", "vfio-pci,host=1"], ["-device", "virtio-rng-pci,x=1"]):
            meta = self.taken()
            meta["cmd"] += [a.replace("%s", meta["workdir"]) for a in more]
            with self.subTest(more=more), self.assertRaisesRegex(ToolError, "%s.*COAL_QEMU_ARGS" % more[0]):
                self.restored(meta)

    def test_a_snapshot_under_kvm_needs_kvm(self):
        self.stub("qemu-system-x86_64-microvm")
        with mock.patch.object(machine_mod, "kvm_usable", lambda: True):
            meta = self.taken(COAL_ACCEL="kvm")
            self.assertIn("kvm", self.restored(meta, COAL_ACCEL="auto"))
            with self.assertRaisesRegex(ToolError, "taken under KVM"):
                self.restored(meta, COAL_ACCEL="tcg")

    def test_coal_restore_runs_it(self):
        meta = dict(self.taken(COAL_MACHINE="pc", COAL_NET="open"), memory_mb=512, kernel_bytes=512, ram_in_file=False, generation=0)
        meta["cmd"][0] = "/bin/false"
        with open(os.path.join(self.dir, "meta.json"), "w") as f:
            json.dump(meta, f)
        os.unlink(self.argv)
        with mock.patch.object(vmfork, "make_overlay", lambda base, top, base_format: top), self.assertRaisesRegex(ToolError, "exited"):
            vmfork.load(Machine(), self.dir)
        with open(self.argv) as f:
            argv = json.load(f)
        self.assertIn(RESTRICTED, argv)
        self.assertNotIn(vmfork.WD, " ".join(argv))


if __name__ == "__main__":
    quiet.main()
