#!/usr/bin/env python3
"""Boots the self-contained VM images (coal.iso, coal-disk.img; `cmake --build BUILD --target vmimage`) the way a
hypervisor would: BIOS firmware, GRUB from the image, generic PC devices only (i440FX or Q35, IDE or AHCI, e1000,
no virtio, no -kernel/-initrd/-append, no fw_cfg files), CPU models of real hardware, 1 and 4 CPUs.

Each case waits for the kernel to mount its root and start init, types a command line on the PS/2 keyboard into the
shell on the VGA console (the Norwegian layout, the kernel's default), reads the command's output on COM1
(the command redirects to /dev/ttyS0), types `poweroff` (one case: `reboot`) and expects QEMU to exit by itself: ACPI S5 (the reset, under -no-reboot).

    tools/vmtest/vmboot_test.py --build /path/to/build [--case NAME ...] [--list]

Uses KVM (-accel kvm -cpu host) when /dev/kvm is usable and COAL_ACCEL is not "tcg"; COAL_ACCEL=kvm insists on it.
Waits while /tmp/gate_load.lock exists (the shared test host's load-step marker).
"""
import argparse
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

# name, image (iso|disk), machine, disk attachment, cpu, smp, expected root device
CASES = [
    ("pc-ide-skylake-1",   "disk", "pc",  "ide",      "Skylake-Client", 1, "hda1"),
    ("q35-ahci-skylake-4", "disk", "q35", "ahci",     "Skylake-Client", 4, "sda1"),
    ("pc-ahci-epyc-4",     "disk", "pc",  "ahci-dev", "EPYC",           4, "sda1"),
    ("q35-ahci-epyc-1",    "disk", "q35", "ahci",     "EPYC",           1, "sda1"),
    ("q35-iso-epyc-4",     "iso",  "q35", "cdrom",    "EPYC",           4, "ram"),
    ("pc-iso-skylake-1-reboot", "iso", "pc", "cdrom",  "Skylake-Client", 1, "ram"),     # ends with reboot
    # VMware-like: AHCI and an 82545EM NIC behind a PCI-to-PCI bridge (bus 1), 2 CPUs
    ("pc-bridge-82545em-2", "disk", "pc", "bridge",   "Skylake-Client", 2, "sda1"),
]

# Norwegian layout (the kernel's default keymap): QEMU key names are US key positions.
NO_KEYS = {" ": "spc", "/": "shift-7", "-": "slash", ".": "dot", ">": "shift-less", "\n": "ret", "|": "alt_r-less",
           "=": "shift-0", "_": "shift-slash"}

COMMAND = "uname -a >/dev/ttyS0; cat /proc/cpuinfo >/dev/ttyS0; echo VMTEST-DONE >/dev/ttyS0\n"
POWEROFF = "poweroff\n"
REBOOT = "reboot\n"                                       # with -no-reboot, QEMU exits at the reset


def key_name(ch):
    if ch.isalpha():
        return "shift-" + ch.lower() if ch.isupper() else ch
    if ch.isdigit():
        return ch
    if ch == ";":
        return "shift-comma"
    return NO_KEYS[ch]


def accel():
    """(accelerator arguments, label): KVM with the host CPU when it is there, else TCG with the case's CPU model."""
    want = os.environ.get("COAL_ACCEL", "auto")
    kvm_ok = os.access("/dev/kvm", os.R_OK | os.W_OK)
    if want == "kvm" and not kvm_ok:
        sys.exit("COAL_ACCEL=kvm but /dev/kvm is not usable")
    if want != "tcg" and kvm_ok:
        return ["-accel", "kvm"], "kvm"
    return ["-accel", "tcg,thread=multi"], "tcg"


def wait_gate():
    while os.path.exists("/tmp/gate_load.lock"):
        time.sleep(20)


class Monitor:
    def __init__(self, path, deadline):
        while not os.path.exists(path):
            if time.monotonic() > deadline:
                raise RuntimeError("no monitor socket")
            time.sleep(0.1)
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.s.settimeout(0.2)
        self._drain()

    def _drain(self):
        try:
            while self.s.recv(65536):
                pass
        except (socket.timeout, BlockingIOError):
            pass

    def cmd(self, line):
        self.s.sendall((line + "\n").encode())
        self._drain()

    def type(self, text):
        for ch in text:
            self.cmd("sendkey " + key_name(ch))
            time.sleep(0.03)


def read(path):
    try:
        with open(path, "rb") as f:
            return f.read().decode("latin-1")
    except FileNotFoundError:
        return ""


def wait_for(path, pattern, deadline, proc):
    while time.monotonic() < deadline:
        m = re.search(pattern, read(path))
        if m:
            return m
        if proc.poll() is not None:
            return None
        time.sleep(0.5)
    return None


def run_case(case, build, workdir, timeout):
    name, image, machine, attach, cpu, smp, root = case
    acc, label = accel()
    # The monitor socket goes to /tmp: a Windows drive mounted in WSL2 (and some shared folders) cannot hold a socket.
    log, mon = os.path.join(workdir, name + ".serial"), os.path.join(tempfile.mkdtemp(prefix="coalvm-"), name + ".mon")
    cmd = ["qemu-system-x86_64", "-machine", machine, "-m", "512", "-smp", str(smp), "-display", "none", "-no-reboot",
           "-serial", "file:" + log, "-monitor", "unix:%s,server=on,wait=off" % mon]
    if attach == "bridge":
        cmd += ["-device", "pci-bridge,id=br1,chassis_nr=1", "-netdev", "user,id=n0",
                "-device", "e1000-82545em,netdev=n0,bus=br1,addr=1"]
    else:
        cmd += ["-nic", "user,model=e1000"]
    cmd += acc + ["-cpu", "host" if label == "kvm" else cpu]
    if image == "iso":
        cmd += ["-cdrom", os.path.join(build, "coal.iso"), "-boot", "d"]
    else:
        cmd += ["-drive", "file=%s,if=none,id=d,format=raw,snapshot=on" % os.path.join(build, "coal-disk.img")]
        if attach == "ide":
            cmd += ["-device", "ide-hd,drive=d,bus=ide.0"]
        elif attach == "ahci":                              # q35: the ICH9 AHCI controller on the board
            cmd += ["-device", "ide-hd,drive=d,bus=ide.0"]
        else:                                               # pc: a separate ICH9 AHCI card, as VirtualBox's SATA
            cmd += ["-device", "ahci,id=sata" + (",bus=br1,addr=2" if attach == "bridge" else ""),
                    "-device", "ide-hd,drive=d,bus=sata.0"]
    for f in (log, mon):                                    # a log of an earlier run must not satisfy the checks
        if os.path.exists(f):
            os.unlink(f)
    start = time.monotonic()
    deadline = start + timeout
    proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    problems = []
    try:
        if not wait_for(log, r"starting /sbin/init", deadline, proc):
            problems.append("init not started")
            if proc.poll() is not None:                     # QEMU itself gave up: say why
                problems.append("qemu exited %d: %s" % (proc.returncode, proc.stderr.read().decode("latin-1").strip()[-400:]))
            return problems, read(log), label
        text = read(log)
        if root == "ram":
            if not re.search(r"ram: \d+ sectors", text):
                problems.append("no RAM disk from the GRUB module")
        elif not re.search(r"PARTUUID=\w+-01 is %s" % root, text):
            problems.append("root is not %s" % root)
        if smp > 1 and not re.search(r"%d of %d CPUs up" % (smp, smp), text):
            problems.append("not all %d CPUs up" % smp)
        mon_ = Monitor(mon, deadline)
        time.sleep(3)                                       # init opens the console and starts the shell
        for attempt in range(3):                            # a key typed before the shell reads is not lost, but retry
            mon_.type(COMMAND)
            if wait_for(log, r"VMTEST-DONE", min(deadline, time.monotonic() + 30), proc):
                break
        text = read(log)
        if "VMTEST-DONE" not in text:
            problems.append("the command typed on the keyboard produced no output")
        else:
            out = text[text.index("starting /sbin/init"):]
            if not re.search(r"processor\s*:\s*%d" % (smp - 1), out):
                problems.append("/proc/cpuinfo does not show %d CPUs" % smp)
        if not re.search(r"dhcp: lease", text):
            problems.append("no DHCP lease over e1000")
        action = REBOOT if name.endswith("-reboot") else POWEROFF
        mon_.type(action)
        try:
            proc.wait(timeout=max(5, deadline - time.monotonic()))
        except subprocess.TimeoutExpired:
            problems.append("%s did not stop the VM" % action.strip())
        return problems, read(log), label
    finally:
        if proc.poll() is None:
            proc.kill()
            proc.wait()


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--build", required=True)
    ap.add_argument("--case", action="append", help="run only these (default: all)")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--timeout", type=int, default=240, help="seconds per case")
    ap.add_argument("--keep", help="directory for the serial logs")
    args = ap.parse_args()
    if args.list:
        for c in CASES:
            print("%-20s %-4s -machine %-3s %-8s -cpu %-15s -smp %d  root %s" % c)
        return 0
    if not shutil.which("qemu-system-x86_64"):
        sys.exit("qemu-system-x86_64 is not installed")
    for f in ("coal.iso", "coal-disk.img"):
        if not os.path.exists(os.path.join(args.build, f)):
            sys.exit("%s missing: cmake --build %s --target vmimage" % (f, args.build))
    cases = [c for c in CASES if not args.case or c[0] in args.case]
    workdir = args.keep or tempfile.mkdtemp(prefix="coal-vmboot-")
    os.makedirs(workdir, exist_ok=True)
    failed = 0
    for case in cases:
        wait_gate()
        t0 = time.monotonic()
        problems, log, label = run_case(case, args.build, workdir, args.timeout)
        verdict = "PASS" if not problems else "FAIL"
        failed += bool(problems)
        print("%s %-20s %5.1fs %s %s" % (verdict, case[0], time.monotonic() - t0, label, "; ".join(problems)), flush=True)
        if problems:
            print("  serial log: %s" % os.path.join(workdir, case[0] + ".serial"))
    if not args.keep and not failed:
        shutil.rmtree(workdir, ignore_errors=True)
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
