"""What a gateway runs to restore a VM snapshot: its own program, paths and network policy, whatever the snapshot's command line says.
A stub stands in for QEMU; no VM starts (a real restore: tools/harness/fork_test.py)."""
import json
import os
import shutil
import struct
import sys
import unittest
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

    def restored(self, meta, virtio=None, **env):
        with mock.patch.dict(os.environ, env):
            return vmfork.stored_command(meta, self.dir, Machine(virtio=virtio).virtio)

    def test_every_configuration_comes_back_as_it_was(self):
        pc = {"COAL_MACHINE": "pc"}
        for env, virtio in ((pc, None), (pc, "blk"), (pc, "blk,console"), (pc, "blk,port,console"), (pc, "blk,port,rng,vsock=7"), ({}, None),
                            ({}, "blk,console"), ({}, "blk"), ({"COAL_FREE_PAGES": "0"}, None), ({"COAL_FREE_PAGES": "200"}, None),
                            ({"COAL_QEMU_ARGS": "-device virtio-rng-pci -name x"}, None), (dict(pc, COAL_NIC="none"), None), (dict(pc, COAL_CPUS="2"), None)):
            with self.subTest(env=env, virtio=virtio), mock.patch.object(os, "sched_getaffinity", lambda pid: {0, 1}):
                meta = self.taken(virtio, **env)
                want = [a.replace(meta["workdir"], vmfork.WD).replace("top0.qcow2", "disk.qcow2") for a in meta["cmd"]]
                self.assertEqual(self.restored(meta, virtio, **env), want)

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

    def test_a_vsock_device_is_there_only_when_this_gateway_has_it(self):
        meta = self.taken("blk,port,vsock=7", COAL_MACHINE="pc")
        self.assertIn("vhost-vsock-pci,guest-cid=7,disable-legacy=on", self.restored(meta, "blk,port,vsock=7"))
        for virtio in (None, "blk,port", "blk,port,vsock=8"):
            with self.subTest(virtio=virtio), self.assertRaisesRegex(ToolError, "vsock device .*--virtio"):
                self.restored(meta, virtio)
        self.files()
        self.assertIn("vsock device", self.load(meta))                                 # coal_restore hands its own devices over

    def test_the_program_and_the_kernel_are_the_gateways(self):
        meta = self.taken()
        meta["cmd"][0] = "/bin/false"
        meta["cmd"][meta["cmd"].index("-kernel") + 1] = "/etc/passwd"
        cmd = self.restored(meta)
        self.assertEqual(cmd[0], os.path.join(self.dir, "qemu-system-x86_64"))
        self.assertEqual(cmd[cmd.index("-kernel") + 1], os.path.join(self.dir, "kernel.bin"))

    def test_more_arguments_than_the_snapshot_had(self):
        meta = self.taken()
        with self.assertRaisesRegex(ToolError, "COAL_QEMU_ARGS is '-device virtio-rng-pci' now"):
            self.restored(meta, COAL_QEMU_ARGS="-device virtio-rng-pci")

    def test_a_build_directory_with_any_name(self):
        meta = self.taken()
        build = "/home/u/coal-snapshots/build"
        m = mock.Mock(workdir=vmfork.WD, qemu_cmd=vmfork.stored_command(meta, build))
        cmd = vmfork.child_command(m, "/dev/shm/coal-restore0-x", None, "ram", True)
        self.assertEqual(cmd[cmd.index("-kernel") + 1], build + "/kernel.bin")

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

    def files(self, version=3, backing=0, features=0, magic=b"QFI\xfb"):
        """The files of a snapshot; of the disk only the header."""
        for name, data in (("state", b""), ("ram", b""), ("disk.qcow2", struct.pack(">4sIQ56xQ", magic, version, backing, features))):
            with open(os.path.join(self.dir, name), "wb") as f:
                f.write(data)

    def test_a_disk_that_names_another_file_is_refused(self):
        for ok in ({}, {"version": 2, "features": 4}, {"features": 1}):                       # version 2 has no such field
            self.files(**ok)
            vmfork.check_files(self.dir, True)
        for bad in ({"backing": 104}, {"version": 2, "backing": 72}, {"features": 4}, {"magic": b"\0\0\0\0"}):
            self.files(**bad)
            with self.subTest(bad=bad), self.assertRaisesRegex(ToolError, "stands alone"):
                vmfork.check_files(self.dir, True)

    @unittest.skipUnless(shutil.which("qemu-img"), "needs qemu-img")
    def test_images_as_qemu_img_writes_them(self):
        self.files()
        disk = os.path.join(self.dir, "disk.qcow2")
        base = os.path.join(self.dir, "disk.img")
        vmfork._img(["convert", "-O", "qcow2", base, disk])                              # as save() does
        vmfork.check_files(self.dir, True)
        for args in (["-b", base, "-F", "raw", disk], ["-o", "data_file=%s.data" % disk, disk, "1M"]):
            vmfork._img(["create", "-q", "-f", "qcow2"] + args)
            with self.subTest(args=args), self.assertRaisesRegex(ToolError, "stands alone"):
                vmfork.check_files(self.dir, True)

    def test_a_link_in_a_snapshot_is_refused(self):
        for name in ("state", "ram", "disk.qcow2"):
            self.files()
            os.rename(os.path.join(self.dir, name), os.path.join(self.dir, "other"))
            os.symlink("other", os.path.join(self.dir, name))
            with self.subTest(name=name), self.assertRaisesRegex(ToolError, name + " of the snapshot is not a regular file"):
                vmfork.check_files(self.dir, True)
            os.unlink(os.path.join(self.dir, name))
        self.files()
        os.unlink(os.path.join(self.dir, "ram"))
        vmfork.check_files(self.dir, False)                                            # its memory is in the state

    def load(self, meta):
        """vmfork.load of a snapshot in self.dir with the stub as QEMU; the error it ends with."""
        with open(os.path.join(self.dir, "meta.json"), "w") as f:
            json.dump(dict(dict(memory_mb=512, kernel_bytes=512, ram_in_file=False, generation=0), **meta), f)
        if os.path.exists(self.argv):
            os.unlink(self.argv)
        with mock.patch.object(vmfork, "make_overlay", lambda base, top, base_format: top), self.assertRaises(ToolError) as e:
            vmfork.load(Machine(), self.dir)
        return str(e.exception)

    def test_coal_restore_looks_at_the_files(self):
        meta = self.taken()
        self.files(backing=104)
        self.assertIn("stands alone", self.load(meta))
        self.assertFalse(os.path.exists(self.argv), "QEMU was started")

    def test_an_unknown_agent_link_is_refused(self):
        """Its name becomes part of the path of the socket that the gateway talks to."""
        self.files()
        self.assertIn("unknown agent link: '../x.sock'", self.load(dict(self.taken(), link_file="../x.sock")))
        self.assertFalse(os.path.exists(self.argv), "QEMU was started")

    def test_a_restored_vm_does_not_get_the_gateways_secrets(self):
        meta = self.taken(COAL_MACHINE="pc")
        self.files()
        with mock.patch.dict(os.environ, {"CANARY_API_KEY": "1"}):
            self.load(meta)
        with open(self.argv + ".env") as f:
            env, _ = json.load(f)
        self.assertNotIn("CANARY_API_KEY", env)
        self.assertIn("PATH", env)

    def test_coal_restore_runs_it(self):
        meta = self.taken(COAL_MACHINE="pc", COAL_NET="open")
        meta["cmd"][0] = "/bin/false"
        self.files()
        self.assertIn("exited", self.load(meta))
        with open(self.argv) as f:
            argv = json.load(f)
        self.assertIn(RESTRICTED, argv)
        self.assertNotIn(vmfork.WD, " ".join(argv))


if __name__ == "__main__":
    quiet.main()
