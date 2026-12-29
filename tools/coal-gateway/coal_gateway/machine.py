"""The Coal OS virtual machine: build, boot in QEMU, snapshots, and the link to agentd (virtio console, COM2 or vsock)."""
import ctypes
import os
import queue
import re
import resource
import shutil
import signal
import socket
import sys
import subprocess
import tempfile
import collections
import threading
import time
import uuid

from .agent import AgentClient, scaled, wait_any_ready
from .errors import ToolError
from .transport import parse_address
from . import vmfork

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, "tools", "testkit"))
try:
    from testkit import slots  # noqa: E402  host-wide admission: no QEMU starts without a free slot
except ImportError:            # the gateway shipped without the test kit
    class slots:               # noqa: N801
        @staticmethod
        def acquire(label=""):
            return type("NoSlot", (), {"release": staticmethod(lambda: None)})()
SRC_DIR = os.path.join(ROOT, "src", "CoalOS")
PROTO_VERSION = 1


VIRTIO_FEATURES = ("blk", "console", "port", "rng", "vsock")
VSOCK_PORT = 1024
DEFAULT_VIRTIO = "blk,port"         # agentd on a virtio-serial port: a frame is one buffer, not a port access per byte
VPORT = "/dev/vport0p1"             # port 1 of the virtio-console device, the guest's end of a "port" link
LINK_FILE = "com2.sock"             # the agentd link's socket in the work directory (the name predates virtio)
SERIAL_FILE = "ttyS1.sock"          # COM2 beside a virtio link: where agentd goes when the guest lacks the device
LINK_NAMES = {"vsock": "vsock", "port": "virtio serial port (%s)" % VPORT, "console": "virtio console (/dev/hvc0)",
              "com2": "COM2 (/dev/ttyS1)"}


def parse_virtio(spec):
    """'blk,port,console,rng,vsock[=CID]' -> {feature: value}; empty for no virtio. Raises ValueError."""
    out = {}
    for item in (spec or "").split(","):
        name, _, val = item.strip().partition("=")
        if not name:
            continue
        if name not in VIRTIO_FEATURES or (val and name != "vsock") or (val and not val.isdigit()):
            raise ValueError("--virtio takes a comma list of %s (vsock=CID), got %r" % (", ".join(VIRTIO_FEATURES), item))
        out[name] = int(val) if val else 3
    return out


def default_memory_mb():
    try:
        return max(16, min(4096, int(os.environ.get("COAL_MEMORY_MB", "512"))))
    except ValueError:
        return 512


MAX_CPUS = 16                                       # include/kernel/cpu/percpu.h


def cpu_count():
    """Virtual CPUs of a sandbox: $COAL_CPUS, default 1. More than the host has are refused: under a kernel with one big lock a
    virtual CPU that the host does not run can hold up all the others."""
    raw = os.environ.get("COAL_CPUS", "") or "1"
    have = len(os.sched_getaffinity(0))
    if not raw.isdigit() or not 1 <= int(raw) <= MAX_CPUS:
        raise ToolError("COAL_CPUS must be a number from 1 to %d, got %r" % (MAX_CPUS, raw))
    if int(raw) > have:
        raise ToolError("COAL_CPUS=%s, but this host has %d CPU%s for the gateway" % (raw, have, "" if have == 1 else "s"))
    return int(raw)


def one_cpu_for_recording():
    """Record and replay work with one CPU only: a recording under COAL_CPUS=2 would quietly be of another machine."""
    if (os.environ.get("COAL_CPUS", "") or "1") != "1":
        raise ToolError("COAL_CPUS=%s: a recorded run or session has one CPU (QEMU cannot record several). Start the gateway without "
                        "COAL_CPUS to record." % os.environ["COAL_CPUS"])


NET_MODES = {
    "restricted": "user,model=e1000,restrict=on",   # default: the guest reaches nothing outside QEMU (no host, no LAN, no internet)
    "open": "user,model=e1000",                     # opt-in: NAT to the host's loopback (10.0.2.2), its LAN and the internet
}


def prebuilt():
    """True when $COAL_PREBUILT asks for the images in the build directory as they are: nothing is built, so a host
    without CMake and the compilers can run a build directory that was made elsewhere."""
    return os.environ.get("COAL_PREBUILT", "") not in ("", "0")


def holds_back(qemu_cmd, link_file):
    """True when the link behind socket `link_file` of this QEMU command line keeps guest output for a slow host reader:
    the 16550 and a virtserialport do; a virtconsole drops what the socket cannot take at once (about 180 KiB)."""
    ids = [m.group(1) for a in qemu_cmd for m in [re.match(r"socket,id=([^,]+),path=.*/%s," % re.escape(link_file), a)] if m]
    return not any(a.startswith("virtconsole,chardev=%s" % i) for a in qemu_cmd for i in ids)


def kvm_usable():
    """True when this process can open /dev/kvm for reading and writing."""
    return os.access("/dev/kvm", os.R_OK | os.W_OK)


def accel_args(recording=False):
    """QEMU accelerator arguments: KVM with the host CPU when /dev/kvm is usable, else TCG.

    $COAL_ACCEL forces a mode: "kvm" (an error without /dev/kvm), "tcg", or "auto" (the default). A recorded session
    always runs on TCG: record/replay needs TCG with icount."""
    mode = os.environ.get("COAL_ACCEL", "auto") or "auto"
    if mode not in ("auto", "kvm", "tcg"):
        raise ToolError("COAL_ACCEL must be auto, kvm or tcg, got %r" % mode)
    if recording or mode == "tcg":
        return ["-accel", "tcg"]
    if mode == "kvm" and not kvm_usable():
        raise ToolError("COAL_ACCEL=kvm but /dev/kvm is missing or not accessible")
    if kvm_usable():
        return ["-accel", "kvm", "-cpu", "host"]
    return ["-accel", "tcg"]


MACHINES = ("pc", "microvm")
# QEMU's microvm: no PCI, VGA, IDE, floppy, USB or PS/2; virtio devices on MMIO, their interrupts on the 8259 (IRQ 5 to 12,
# which needs acpi=off: with ACPI they start at 16, and Coal polls such a line once a millisecond instead of sleeping).
MICROVM = "microvm,acpi=off,pic=on,pit=on,rtc=on"
SMALL_QEMU = "qemu-system-x86_64-microvm"           # Ubuntu's program with no other machine than microvm, and no TCG
# QEMU options that mean the same on both machines. $COAL_QEMU_ARGS with any other one was written for a PC (a disk, a card, a drive).
EITHER_MACHINE = {"-accel", "-cpu", "-D", "-d", "-gdb", "-global", "-icount", "-m", "-monitor", "-msg", "-name", "-no-reboot", "-overcommit",
                  "-pidfile", "-qmp", "-rtc", "-S", "-s", "-seed", "-smp", "-snapshot", "-trace"}
PC_GATEWAY = "To get both, start the gateway without COAL_MACHINE, or with COAL_MACHINE=pc, and call coal_boot with screen=true."


def machine_asked():
    """The QEMU machine $COAL_MACHINE names, "pc" or "microvm"; "" when the gateway is to choose."""
    kind = os.environ.get("COAL_MACHINE", "")
    if kind and kind not in MACHINES:
        raise ToolError("COAL_MACHINE must be one of %s, got %r" % (", ".join(MACHINES), kind))
    return kind


def ata_disk_args(disk):
    """The disk on the first ATA channel. The format is named: with -hda QEMU guesses it from the first bytes, which the guest writes,
    and an image header can name other files of the host."""
    return ["-drive", "file=%s,format=raw,if=ide,index=0,media=disk" % disk.replace(",", ",,")]


def free_pages_args(bus, modern):
    """The device over which the guest tells QEMU which memory it does not use, so that the host gets it back
    (kernel/drivers/virtio/virtio_balloon.c). COAL_FREE_PAGES=0 leaves it out, COAL_FREE_PAGES=MS sets how long it waits."""
    if os.environ.get("COAL_FREE_PAGES", "1") == "0":
        return []
    return ["-device", "virtio-balloon-%s,free-page-reporting=on%s" % (bus, modern)]


def why_not_microvm(virtio, screen=False):
    """Why this configuration needs the PC machine; "" when it does not."""
    if "blk" not in virtio:
        return "the disk is not virtio (--virtio blk)"
    if "vsock" in virtio or "rng" in virtio:
        return "vsock and rng are PCI devices here"
    if os.environ.get("COAL_NIC") or (os.environ.get("COAL_NET") or "restricted") != "restricted":
        return "the guest's network card (e1000) is a PCI device"
    if screen:
        return "a screen and a keyboard were asked for"
    if not machine_asked():
        other = [a for a in os.environ.get("COAL_QEMU_ARGS", "").split() if a.startswith("-") and a not in EITHER_MACHINE]
        if other:
            return "COAL_QEMU_ARGS has %s, which may need it" % " ".join(other)
    return ""


def qemu_binary(microvm=False, kvm=False):
    """The QEMU program: for a microvm under KVM Ubuntu's small qemu-system-x86_64-microvm when it is installed (the same
    source, a quarter of the size, a dozen libraries instead of fifty; it has no TCG), else qemu-system-x86_64."""
    names = ([SMALL_QEMU] if microvm and kvm else []) + ["qemu-system-x86_64"]
    return next((p for p in map(shutil.which, names) if p), None)


def has_microvm(qemu):
    """True when this QEMU program can make the machine MICROVM describes: it came with QEMU 4.2, its acpi switch later, and a
    distribution may leave it out. Asking takes about 10 ms."""
    if os.path.basename(qemu) == SMALL_QEMU:
        return True
    try:
        p = subprocess.run([qemu, "-machine", "microvm,help"], stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=10)
    except (OSError, subprocess.TimeoutExpired):
        return False
    return all(re.search(r"(^\s*|\.)%s=" % o.split("=")[0], p.stdout, re.M) for o in MICROVM.split(",")[1:])


def nic_arg():
    """The -nic value: $COAL_NIC as given, else the mode named by $COAL_NET (default restricted)."""
    nic = os.environ.get("COAL_NIC")
    if nic:
        return nic
    mode = os.environ.get("COAL_NET", "restricted") or "restricted"
    if mode not in NET_MODES:
        raise ToolError("COAL_NET must be one of %s, got %r" % (", ".join(sorted(NET_MODES)), mode))
    return NET_MODES[mode]

class Machine:
    """One guest: QEMU started by us, or an agentd that is already running (--attach)."""

    def __init__(self, attach=None, virtio=None):
        self.virtio = parse_virtio(virtio if virtio is not None else os.environ.get("COAL_VIRTIO", DEFAULT_VIRTIO))
        self.link_file = LINK_FILE            # the socket agentd answered on (a fork or a restored VM uses the same one)
        self.link_name = ""                   # the link in words, for coal_status
        self.fallback_link = None             # set by _virtio_setup: a second address agentd may be on
        self.link_kind = "com2"               # set by _virtio_setup: vsock, port, console or com2
        self.proc = None
        self.slot = None
        self.workdir = None
        self.agent = None
        self.attached = attach is not None
        if attach:
            self.agent = AgentClient(parse_address(attach))
        self.build_dir = os.environ.get("COAL_BUILD_DIR", os.path.join(ROOT, "build", "coal-mcp"))
        self.lock = threading.Lock()
        self.ended = False                    # a copy that a commit or an abort has ended: nothing starts in it again
        self.forkable = False
        self.memory_mb = default_memory_mb()
        self.keep_dirs = []                   # work directories of VMs that a running one still reads from
        self.generation = 0                   # restores and forks this VM went through
        self.ws_override = None               # a child's workspace id
        self.disk_file = None                 # the disk layer the VM writes to (forkable VMs)
        self.qemu_cmd = []
        self.with_screen = False              # coal_boot screen=true: a restore or reset boots with one again
        self.ram_private = False
        self.branch = None                    # vmfork.Branch while children exist
        self.ctx = None                       # context.ContextMounts: the host directories mounted in this VM
        self.children = {}                    # workspace_id -> child Machine of the branch
        self.last_used = time.monotonic()     # last tool call that reached this VM (a branch with no use is aborted)

    # paths inside the work directory
    def _p(self, name):
        return os.path.join(self.workdir, name)

    @property
    def microvm(self):
        """True when this VM is (or is being started as) a QEMU microvm. It follows qemu_cmd, which forks and restores copy."""
        return MICROVM in " ".join(self.qemu_cmd)

    @property
    def machine_type(self):
        return "microvm" if self.microvm else "pc"

    def running(self):
        return self.proc is not None and self.proc.poll() is None

    def build(self, clean=False, target=None, timeout=900):
        if prebuilt():
            raise ToolError("COAL_PREBUILT is set: this gateway uses the images in %s as they are and builds nothing. "
                            "Unset COAL_PREBUILT on the gateway host to build." % self.build_dir)
        if shutil.which("cmake") is None:
            raise ToolError("cmake is not installed")
        if clean:
            shutil.rmtree(self.build_dir, ignore_errors=True)
        os.makedirs(self.build_dir, mode=0o700, exist_ok=True)
        steps = [["cmake", "-S", SRC_DIR, "-B", self.build_dir],
                 ["cmake", "--build", self.build_dir, "-j", str(os.cpu_count() or 2)]
                 + (["--target", target] if target else [])]
        text, ok = "", True
        for cmd in steps:
            try:
                p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                   timeout=timeout)
            except subprocess.TimeoutExpired:
                raise ToolError("build timed out after %ds" % timeout)
            text += p.stdout.decode("utf-8", "replace")
            if p.returncode != 0:
                ok = False
                break
        return ok, text

    def images(self):
        return (os.path.join(self.build_dir, "kernel.iso"),
                os.path.join(self.build_dir, "disk.img"))

    def boot_images(self):
        """The files this configuration boots from: the kernel (kernel.bin with virtio devices, else kernel.iso) and the disk."""
        iso, disk = self.images()
        return [os.path.join(self.build_dir, "kernel.bin") if self.virtio else iso, disk]

    def check_prebuilt(self):
        missing = [p for p in self.boot_images() if not os.path.isfile(p)]
        if missing:
            raise ToolError("COAL_PREBUILT is set but %s missing: %s. Copy a complete build directory (kernel.bin, kernel.iso, "
                            "disk.img) to %s, point --build-dir / COAL_BUILD_DIR at one, or unset COAL_PREBUILT to build."
                            % ("a boot image is" if len(missing) == 1 else "boot images are", ", ".join(missing), self.build_dir))

    def _com2_args(self, path):
        if self.microvm:                                             # the machine makes COM1 only and ignores a second -serial
            return ["-chardev", "socket,id=com2,path=%s,server=on,wait=off" % path, "-device", "isa-serial,chardev=com2,index=1"]
        return ["-serial", "unix:%s,server=on,wait=off" % path]

    def _virtio_setup(self, disk, com2, disk_format="raw"):
        """QEMU arguments, kernel command line and agentd link address for the configured virtio devices.

        With virtio the kernel is booted directly (-kernel) so it can be given a command line. The link is the
        vsock port if the guest has one, else a virtio-serial port ("port": /dev/vport0p1, a virtserialport), else the
        virtio console ("console": /dev/hvc0, a virtconsole), else COM2. A port and a console are not the same to QEMU:
        it throws a console's output away while the host socket is full and keeps a port's buffers until it has
        delivered them, so "port" is the link for data. Beside a port or console link the guest also gets COM2 on a
        socket of its own (self.fallback_link): agentd uses it when the device it was told to use does not exist.
        """
        v, args, cmdline = self.virtio, [], ["root=vda" if "blk" in self.virtio else "root=hda"]
        bus = "device" if self.microvm else "pci"
        modern = "" if self.microvm else ",disable-legacy=on"             # microvm: -global virtio-mmio.force-legacy=false
        self.fallback_link = None
        self.link_kind = "vsock" if "vsock" in v else "port" if "port" in v else "console" if "console" in v else "com2"
        if "blk" in v:
            args += ["-drive", "file=%s,if=none,id=root,format=%s" % (disk, disk_format),
                     "-device", "virtio-blk-%s,drive=root%s" % (bus, modern)]
        else:
            args += ata_disk_args(disk)
        if "port" in v:
            args += ["-device", "virtio-serial-%s,max_ports=2%s" % (bus, modern),
                     "-chardev", "socket,id=agent0,path=%s,server=on,wait=off" % com2,
                     "-device", "virtserialport,chardev=agent0,nr=1,name=coal.agent"]
            if "console" in v:                                       # /dev/hvc0 exists too; nothing listens on it
                args += ["-chardev", "null,id=hvc0", "-device", "virtconsole,chardev=hvc0,nr=0"]
        elif "console" in v:
            args += ["-device", "virtio-serial-%s%s" % (bus, modern),
                     "-chardev", "socket,id=hvc0,path=%s,server=on,wait=off" % com2,
                     "-device", "virtconsole,chardev=hvc0"]
        else:
            args += self._com2_args(com2)
        if self.link_kind in ("port", "console"):
            serial = os.path.join(os.path.dirname(com2), SERIAL_FILE)
            args += self._com2_args(serial)
            self.fallback_link = "unix:" + serial
        args += free_pages_args(bus, modern)
        if "rng" in v:
            args += ["-device", "virtio-rng-pci,disable-legacy=on"]
        if "vsock" in v:
            args += ["-device", "vhost-vsock-pci,guest-cid=%d,disable-legacy=on" % v["vsock"]]
            cmdline.append("agentd.link=vsock:%d" % VSOCK_PORT)
            return args, cmdline, "vsock:%d:%d" % (v["vsock"], VSOCK_PORT)
        if self.link_kind != "com2":
            cmdline.append("agentd.link=" + (VPORT if self.link_kind == "port" else "/dev/hvc0"))
        return args, cmdline, "unix:" + com2

    def check_ended(self):
        if self.ended:
            raise ToolError("%s has ended: its branch was committed or aborted" % self.ws_override)

    def boot(self, rebuild=False, memory_mb=None, snapshot=False, timeout=60, forkable=None, screen=False):
        with self.lock:
            self.check_ended()
            if self.attached:
                return "attached to an existing Coal instance; nothing to boot"
            if self.running():
                if screen:
                    self.need_console()
                return "already running (pid %d)" % self.proc.pid
            accel = accel_args()
            cpus = cpu_count()
            if cpus > 1 and not self.virtio:
                raise ToolError("COAL_CPUS=%d needs virtio devices (--virtio blk,port): only then does the kernel get a command line" % cpus)
            asked = machine_asked()
            if screen and asked == "microvm":
                raise ToolError("COAL_MACHINE=microvm: the VMs of this gateway have no screen and no keyboard. " + PC_GATEWAY)
            why_pc = why_not_microvm(self.virtio, screen) if asked != "pc" else ""
            micro = asked != "pc" and not why_pc
            qemu = qemu_binary(micro, "kvm" in accel)
            if micro and not asked and qemu and not has_microvm(qemu):
                micro, why_pc = False, "%s cannot make one" % qemu
            if qemu is None:
                raise ToolError("qemu-system-x86_64 is not installed")
            self.with_screen = bool(screen)
            iso, disk = self.images()
            note = "on the pc machine, not microvm: %s; " % why_pc if why_pc else ""
            if prebuilt():
                if rebuild:
                    self.build()                                     # raises: nothing is built with COAL_PREBUILT
                self.check_prebuilt()
                note += "prebuilt images; "
            elif rebuild or not (os.path.exists(iso) and os.path.exists(disk)):
                ok, text = self.build()
                if not ok:
                    raise ToolError("build failed:\n" + summarize_build(text))
                note += "built OS; "
            else:
                # Pick up kernel source changes; the disk image keeps its files.
                ok, text = self.build(target="iso")
                if not ok:
                    raise ToolError("kernel build failed:\n" + summarize_build(text))
            self._cleanup_workdir()
            self._release_slot()
            vmfork.sweep_stale()                                     # RAM files of gateways that died without cleaning up
            self.slot = slots.acquire("coal-mcp")                  # waits while other guests use the host
            if forkable is None:
                forkable = os.environ.get("COAL_FORKABLE", "") not in ("", "0")
            if forkable and "blk" not in self.virtio:
                raise ToolError("a forkable VM needs the virtio block device (--virtio blk)")
            self.forkable = bool(forkable)
            self.workdir = tempfile.mkdtemp(prefix="coal-mcp-", dir=vmfork.fork_root() if forkable else None)
            os.chmod(self.workdir, 0o700)                            # mode 0700: QEMU monitor and COM2 sockets
            vmfork.stamp_owner(self.workdir)
            com2, mon = self._p("com2.sock"), self._p("monitor.sock")
            self.memory_mb = memory_mb or default_memory_mb()
            cmd = [qemu, "-display", "none", "-m", str(self.memory_mb), "-no-shutdown",
                   "-pidfile", self._p("qemu.pid"),
                   "-serial", "file:" + self._p("com1.log"),
                   "-monitor", "unix:%s,server=on,wait=off" % mon,
                   "-nic", nic_arg()] + accel
            if cpus > 1:
                cmd += ["-smp", str(cpus)]
            if micro:
                cmd[cmd.index("-nic") + 1] = "none"                  # no PCI for the e1000; less than "restricted" gives
                cmd += ["-nodefaults", "-no-user-config", "-global", "virtio-mmio.force-legacy=false"]
            link = "unix:" + com2
            self.fallback_link, self.link_file, self.link_kind = None, LINK_FILE, "com2"
            disk_format = "raw"
            if forkable:                                            # RAM in a file, disk as an overlay: see vmfork.py
                disk = vmfork.make_overlay(disk, self._p("top0.qcow2"))
                disk_format = "qcow2"
                cmd += vmfork.parent_args(self.workdir, self.memory_mb, MICROVM if micro else "pc")
            elif micro:
                cmd += ["-machine", MICROVM]
            self.qemu_cmd = cmd
            if self.virtio:
                args, cmdline, link = self._virtio_setup(disk, com2, disk_format)
                if cpus > 1:
                    cmdline.append("coal.smp=%d" % cpus)
                wait = os.environ.get("COAL_FREE_PAGES", "")
                if wait.isdigit() and int(wait) > 1:
                    cmdline.append("coal.freepages=" + wait)
                cmd += args + ["-kernel", os.path.join(self.build_dir, "kernel.bin"), "-append", " ".join(cmdline)]
            else:
                cmd += ["-cdrom", iso] + ata_disk_args(disk) + ["-boot", "d", "-serial", "unix:%s,server=on,wait=off" % com2]
            if snapshot:
                cmd.append("-snapshot")
            cmd += os.environ.get("COAL_QEMU_ARGS", "").split()
            self.qemu_cmd = list(cmd)
            if forkable:
                self.disk_file = disk
                self.ram_private = False
            try:
                self.proc = start_process(cmd, stdin=subprocess.DEVNULL,
                                          stdout=subprocess.DEVNULL, stderr=subprocess.PIPE,
                                          preexec_fn=qemu_child_setup(small_pages=forkable and "kvm" in accel), start_new_session=True, env=qemu_env(vmfork.shim_env(qemu)))
            except OSError:
                self._release_slot()
                raise
            self.qemu_stderr = collections.deque(maxlen=20)
            self.stderr_thread = threading.Thread(target=_drain, args=(self.proc.stderr, self.qemu_stderr), daemon=True)
            self.stderr_thread.start()
            self.agent = AgentClient(parse_address(link))
            self.agent.explain = self.qemu_fate
            links = [self.agent]
            if self.fallback_link:
                links.append(AgentClient(parse_address(self.fallback_link)))
            self.link_name = LINK_NAMES[self.link_kind]
            self.agent.read_ahead = self.link_kind != "console"      # a virtconsole drops replies that queue up
            for a in links[1:]:
                a.read_ahead = True                                  # COM2
            start = time.monotonic()
            timeout = scaled(timeout)
            deadline = start + timeout
            socks = [a.split(":", 1)[1] for a in (link, self.fallback_link) if a and a.startswith("unix:")]
            while not all(os.path.exists(s) for s in socks) and time.monotonic() < deadline and self.running():
                time.sleep(0.05)
        ready = wait_any_ready(links, max(1.0, deadline - time.monotonic()), self.running)
        for other in links:
            if other is not (ready or self.agent):
                other.close()
        if ready is not None:
            if ready is not self.agent:                              # the guest lacks the device: agentd took the serial port
                missing = VPORT if self.link_kind == "port" else "/dev/hvc0"
                self.agent, self.link_file = ready, SERIAL_FILE
                self.link_name = "%s, the guest has no %s" % (LINK_NAMES["com2"], missing)
                self.agent.explain = self.qemu_fate
                note += "agentd answered on COM2 because the guest has no %s (file transfer is slower); " % missing
            return "%sbooted in %.1fs; agentd is ready" % (note, time.monotonic() - start)
        if not self.running():
            raise ToolError("QEMU exited during boot: %s\n%s" % (self.qemu_fate(), self._log_tail(20)))
        raise ToolError("the VM is running but agentd did not answer within %ds. "
                        "Is /sbin/agentd on the disk image and started by init?\n"
                        "Kernel log tail:\n%s" % (timeout, self._log_tail(30)))

    def _log_tail(self, lines):
        """kernel_log() for an error message: a QEMU that died before it wrote the log must not hide why it died."""
        try:
            return self.kernel_log(lines)
        except ToolError as e:
            return "(%s)" % e

    def qemu_fate(self):
        """What became of QEMU: still running, or its exit code or signal and the last lines of its stderr."""
        if self.proc is None:
            return ""
        code = self.proc.poll()
        if code is None:
            try:                                 # asked because the link just broke: a dying QEMU's sockets close a
                code = self.proc.wait(0.3)       # moment before its exit status is there to be read
            except subprocess.TimeoutExpired:
                return "QEMU is still running (pid %d)" % self.proc.pid
        if getattr(self, "stderr_thread", None):
            self.stderr_thread.join(1.0)
        how = "killed by signal %d" % -code if code < 0 else "exited with code %d" % code
        tail = "\n".join(self.qemu_stderr)
        return "QEMU %s%s" % (how, "; last stderr lines:\n" + tail if tail else "; no stderr output")

    def _release_slot(self):
        if self.slot:
            self.slot.release()
            self.slot = None

    def _cleanup_workdir(self):
        for d in self.keep_dirs:
            shutil.rmtree(d, ignore_errors=True)
        self.keep_dirs = []
        if self.workdir:
            shutil.rmtree(self.workdir, ignore_errors=True)
            self.workdir = None

    def shutdown(self):
        with self.lock:
            if self.attached:
                return "attached instance left running"
            for c in list(self.children.values()):
                vmfork._kill(c)
            self.branch, self.children = None, {}
            if self.agent:
                self.agent.close()
            was = self.running()
            if was:
                try:
                    self._monitor("quit", timeout=2)
                except (ToolError, OSError):
                    pass
                try:
                    self.proc.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
                    self.proc.wait()
            self.proc = None
            self._cleanup_workdir()
            self._release_slot()
            return "stopped" if was else "was not running"

    def reboot(self, timeout=60):
        if self.attached:
            raise ToolError("cannot reboot an attached instance")
        if not self.running():
            raise ToolError("Coal is not running; call coal_boot")
        self._monitor("system_reset")
        time.sleep(0.3)
        if self.agent.wait_ready(timeout, self.running):
            return "rebooted; agentd is ready"
        raise ToolError("rebooted, but agentd did not answer within %ds.\n%s"
                        % (timeout, self.kernel_log(30)))

    def _monitor(self, command, timeout=5.0):
        if not self.running():
            raise ToolError("Coal is not running; call coal_boot")
        s = socket.socket(socket.AF_UNIX)
        s.settimeout(timeout)
        try:
            s.connect(self._p("monitor.sock"))
            _read_until(s, b"(qemu)")
            s.sendall(command.encode() + b"\n")
            if command in ("quit", "q"):
                # The human monitor takes one byte per turn of QEMU's main loop and drops the bytes it has not taken
                # yet when the client hangs up, so a close right after the send loses the command (and the caller
                # waited 3 s and killed QEMU). Hold the connection until QEMU closes it as it exits.
                _read_until(s, None)
                return ""
            out = _read_until(s, b"(qemu)")
        except (OSError, socket.timeout) as e:
            raise ToolError("QEMU monitor: %s" % e)
        finally:
            s.close()
        return out.decode("utf-8", "replace").rsplit("(qemu)", 1)[0]

    def need_console(self):
        if not self.microvm:
            return
        if os.environ.get("COAL_MACHINE") == "microvm":
            how = PC_GATEWAY
        else:
            how = ("To get both: coal_shutdown, then coal_boot with screen=true. That is a new boot from the disk image: running programs "
                   "end%s." % (" and, as this VM is forkable, its disk changes are lost" if self.forkable else ", files stay"))
        raise ToolError("this VM has no screen and no keyboard (it is a QEMU microvm). coal_kernel_log shows what the kernel printed and "
                        "coal_run runs commands without them. " + how)

    def screen(self):
        self.need_console()
        raw = self._monitor("xp /4000bx 0xb8000")
        dump = [l.split(":", 1)[1] for l in raw.splitlines() if re.match(r"^[0-9a-fA-F]+:", l)]
        bytes_ = [int(x, 16) for l in dump for x in re.findall(r"0x([0-9a-fA-F]{2})", l)]
        if len(bytes_) < 4000:
            raise ToolError("could not read VGA memory (graphical mode?)")
        rows = []
        for r in range(25):
            line = "".join(chr(b) if 32 <= b < 127 else " "
                           for b in bytes_[r * 160:(r + 1) * 160:2])
            rows.append(line.rstrip())
        while rows and not rows[-1]:
            rows.pop()
        return "\n".join(rows)

    def kernel_log(self, lines=100):
        if not self.workdir or not os.path.exists(self._p("com1.log")):
            raise ToolError("no kernel log (Coal was not booted by this server)")
        with open(self._p("com1.log"), "rb") as f:
            f.seek(0, os.SEEK_END)
            size = f.tell()
            f.seek(max(0, size - 256 * 1024))
            data = f.read().decode("utf-8", "replace")
        return "\n".join([l for l in data.splitlines() if l.strip()][-lines:])

    @property
    def snap_dir(self):
        return os.path.join(self.build_dir, "snapshots")

    def _snap_path(self, name):
        if not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", name or "") or name.startswith("."):
            raise ToolError("snapshot name must be 1-64 characters of A-Z a-z 0-9 _ . -")
        return os.path.join(self.snap_dir, name + ".img")

    def snapshot(self, name):
        path = self._snap_path(name)
        if self.attached:
            raise ToolError("cannot snapshot an attached instance")
        disk = self.images()[1]
        if not os.path.exists(disk):
            raise ToolError("no disk image yet; call coal_boot")
        if self.running():
            self.need_agent().request("exec", timeout=40, cmd="sync", timeout_ms=30000)
        os.makedirs(self.snap_dir, mode=0o700, exist_ok=True)
        shutil.copyfile(disk, path)
        return "snapshot '%s' saved (%d bytes)" % (name, os.path.getsize(path))

    def restore(self, name=None):
        """Put a snapshot (or, without a name, a freshly built pristine image) in place and reboot."""
        if self.attached:
            raise ToolError("cannot restore an attached instance")
        src = self._snap_path(name) if name else None
        if src and not os.path.exists(src):
            have = sorted(f[:-4] for f in os.listdir(self.snap_dir) if f.endswith(".img")) \
                if os.path.isdir(self.snap_dir) else []
            raise ToolError("no snapshot '%s'. Existing: %s" % (name, ", ".join(have) or "none"))
        if not src and prebuilt():                                   # before the disk image is touched
            raise ToolError("COAL_PREBUILT is set: the pristine image cannot be rebuilt here. Restore a named snapshot "
                            "(coal_restore), or copy the original disk.img back into %s." % self.build_dir)
        was_running = self.running()
        self.shutdown()
        disk = self.images()[1]
        if src:
            shutil.copyfile(src, disk)
        else:
            if os.path.exists(disk):
                os.remove(disk)
            ok, text = self.build()
            if not ok:
                raise ToolError("build failed:\n" + summarize_build(text))
        what = "snapshot '%s'" % name if name else "the pristine image"
        if was_running:
            return "restored %s; %s" % (what, self.boot(screen=self.with_screen))
        return "restored %s; call coal_boot" % what

    # -- whole-VM snapshots and fork (vmfork.py) ----------------------------------------------------------------
    def vm_snap_dir(self, name):
        return os.path.join(self.build_dir, "vmsnap", name)

    def vm_snapshot(self, name):
        """A whole-VM snapshot of a forkable running VM, else the disk-only one."""
        if self.forkable and self.running() and not self.attached:
            self._snap_path(name)                                   # validates the name
            with self.lock:
                secs = vmfork.save(self, name, self.vm_snap_dir(name))
            return "VM snapshot '%s' saved in %.2fs (memory, devices and disk)" % (name, secs)
        return self.snapshot(name)

    def vm_restore(self, name):
        self._snap_path(name)
        d = self.vm_snap_dir(name)
        if os.path.exists(os.path.join(d, "meta.json")):
            with self.lock:
                self.check_ended()
                secs = vmfork.load(self, d)
            return "restored VM snapshot '%s' in %.2fs on the %s machine it was made on; agentd is ready" % (name, secs, self.machine_type)
        return self.restore(name)

    def fork(self, n, pause_parent=False):
        with self.lock:
            self.check_ended()
            return vmfork.fork(self, n, pause_parent)

    def branch_commit(self, workspace_id):
        with self.lock:
            vmfork.commit(self, workspace_id)
        return "branch committed: %s is now the VM" % workspace_id

    def branch_abort(self):
        with self.lock:
            vmfork.abort(self)
        return "branch aborted: the children are gone and the parent runs again"

    def family(self):
        """This VM and every open copy of it, and their copies."""
        out = [self]
        for c in list(self.children.values()):
            out += c.family()
        return out

    def need_agent(self):
        self.last_used = time.monotonic()
        self.check_ended()
        if self.agent is None or (not self.attached and not self.running()):
            raise ToolError("Coal is not running; call coal_boot first")
        return self.agent

    @property
    def workspace_id(self):
        """Stable name of this workspace (disk image plus build directory); minted on first use."""
        if self.ws_override:
            return self.ws_override
        path = os.path.join(self.build_dir, "workspace_id")
        try:
            with open(path) as f:
                return f.read().strip()
        except OSError:
            wid = "ws-" + uuid.uuid4().hex[:8]
            os.makedirs(self.build_dir, mode=0o700, exist_ok=True)
            with open(path, "w") as f:
                f.write(wid + "\n")
            return wid


def _drain(pipe, lines):
    """Keeps the last lines of QEMU's stderr (and the pipe from filling up), and closes the pipe when QEMU is gone."""
    with pipe:
        for raw in iter(pipe.readline, b""):
            lines.append(raw.decode("utf-8", "replace").rstrip())


PR_SET_PDEATHSIG, PR_SET_THP_DISABLE = 1, 41


QEMU_ENV = ("PATH", "HOME", "LANG", "TMPDIR", "LD_LIBRARY_PATH", "QEMU_MODULE_DIR", "LD_PRELOAD", "COAL_PRIVATE_MAP", "COAL_TRIM_MS")


def qemu_env(env=None):
    """The part of an environment (default: ours) that QEMU gets. The rest may hold API keys, which a QEMU bug would give to the guest."""
    env = os.environ if env is None else env
    return {k: env[k] for k in QEMU_ENV if k in env}


def qemu_child_setup(small_pages):
    """What QEMU's process does before it becomes QEMU: leave no core dump (it holds the guest's memory), ask for SIGKILL if this
    server dies without cleanup and, with small_pages, for no transparent huge pages. Those round QEMU's heap and the screen's memory up to 2 MiB pieces; a VM whose
    RAM is a file on tmpfs gains nothing from them under KVM. A VM with ordinary RAM keeps them, and so does TCG, whose translation
    buffer is faster with them."""
    def setup():
        try:
            resource.setrlimit(resource.RLIMIT_CORE, (0, 0))
            libc = ctypes.CDLL("libc.so.6", use_errno=True)
            libc.prctl(PR_SET_PDEATHSIG, signal.SIGKILL)
            if small_pages:
                libc.prctl(PR_SET_THP_DISABLE, 1, 0, 0, 0)
        except (OSError, AttributeError):
            pass
    return setup


class _Starter:
    """One thread that starts processes for the others and lives as long as the gateway."""

    def __init__(self):
        self.pid = os.getpid()
        self.q = queue.Queue()
        threading.Thread(target=self._run, daemon=True, name="qemu-start").start()

    def _run(self):
        while True:
            args, kw, done = self.q.get()
            try:
                done.put((subprocess.Popen(*args, **kw), None))
            except BaseException as e:           # noqa: BLE001 - raised again in the caller's thread
                done.put((None, e))
            del args, kw, done


_starter = None
_starter_lock = threading.Lock()


def start_process(*args, **kw):
    """subprocess.Popen on a thread that does not end before the gateway does. PR_SET_PDEATHSIG (qemu_child_setup) fires when
    the thread that started the process ends, not the process: a VM started by a tool call that runs as an MCP task, or on the
    thread of an HTTP connection, was killed when that call was over."""
    global _starter
    with _starter_lock:
        if _starter is None or _starter.pid != os.getpid():      # a fork (shared.py) has the object but not the thread
            _starter = _Starter()
        starter = _starter
    done = queue.SimpleQueue()
    starter.q.put((args, kw, done))
    proc, error = done.get()
    if error is not None:
        raise error
    return proc


def _read_until(s, marker):
    """Reads until `marker` has arrived or the peer closed; marker None reads until the peer closes."""
    buf = b""
    while marker is None or marker not in buf:
        d = s.recv(4096)
        if not d:
            break
        buf += d
    return buf


def summarize_build(text):
    lines = text.splitlines()
    diag = [l for l in lines if re.search(r"warning:|error:|undefined reference|Error \d", l)]
    head = "%d warning(s), %d error(s)" % (
        sum("warning:" in l for l in lines), sum("error:" in l for l in lines))
    body = diag[:60] if diag else lines[-30:]
    return head + "\n" + "\n".join(body)

