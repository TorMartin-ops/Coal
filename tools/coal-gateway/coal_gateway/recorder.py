"""Replay bundles of single commands: run a command in a fresh guest under QEMU record/replay and keep what is needed
to run it again and get the same bytes (design: reports/replay_bundles.md, mode A).

    record_run(build_dir, "echo hi; cat /proc/uptime")  ->  Bundle (manifest dict + directory)
    replay(bundle_dir)                                  ->  Comparison (identical or the first difference)

The guest boots from a RAM root (no host block device: QEMU 8.2's blkreplay hangs), the command is a script file in
that root run by init, and every input is therefore part of the root image or the kernel command line. The agentd link
is not used: QEMU 8.2.2 does not record chardev input for the link in a way that replays (see the design notes), so a
recorded step cannot talk to the host while it runs. Bundles are written under ~/coal-bundles/sessions.
"""
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time

from . import claims
from .errors import AgentError, ToolError
from .machine import one_cpu_for_recording, qemu_env

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))))
sys.path.insert(0, os.path.join(ROOT, "tools", "testkit"))

FORMAT = 1
SCRIPT = "/cmd.sh"
KEEP = 50


def _qemu():
    try:
        from testkit import qemu
    except ImportError:
        raise ToolError("recording needs the test kit (tools/testkit) next to the gateway")
    if qemu.qemu_binary() is None:
        raise ToolError("qemu-system-x86_64 is not installed")
    return qemu


def bundle_root():
    return os.environ.get("COAL_BUNDLE_DIR") or os.path.join(os.path.expanduser("~"), "coal-bundles", "sessions")


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def _images(build_dir):
    """The kernel and the disk a fresh guest starts from: never disk.img, which holds what earlier VMs wrote to it."""
    kernel = os.path.join(build_dir, "kernel.bin")
    disk = os.path.join(build_dir, "disk.pristine.img")
    if not os.path.exists(disk):
        raise ToolError("no disk.pristine.img in %s. Call coal_build, which makes it and keeps disk.img and the files on it unless a program "
                        "changed; for a build directory made elsewhere copy the file from there. disk.img is not used instead: "
                        "a VM may have written to it" % build_dir)
    if not os.path.exists(kernel):
        raise ToolError("no kernel.bin in %s; build first" % build_dir)
    return kernel, disk


def _check_paths(paths):
    """Guest paths come from an agent or from somebody else's bundle, and end up in a script for debugfs, which can write host files."""
    from testkit import ext2img
    for p in paths:
        try:
            ext2img.mkext2().check_guest_path(p)
        except (ValueError, TypeError, AttributeError) as e:
            raise ToolError("refused guest path: %s" % e)
        if p == "/sbin/init":
            raise ToolError("refused guest path: /sbin/init reports the exit status of the command, so it is always the disk image's own")


def _read_inputs(m, d):
    """The files a bundle puts into the root image: guest path -> bytes. They come from the bundle's own inputs directory only."""
    files = {}
    _check_paths(i["path"] for i in m["inputs"])
    for i in m["inputs"]:
        f = os.path.join(d, "inputs", os.path.basename(i["file"]))
        if i["file"] != "inputs/" + os.path.basename(f) or os.path.islink(f) or os.path.islink(os.path.dirname(f)) or not os.path.isfile(f):
            raise ToolError("cannot replay: the input %r is not a file in the bundle's inputs directory" % i["file"])
        try:
            with os.fdopen(os.open(f, os.O_RDONLY | os.O_NOFOLLOW), "rb") as fh:         # a link put there since the check is not followed
                files[i["path"]] = fh.read()
        except OSError as e:
            raise ToolError("cannot replay: the input %r of the bundle: %s" % (i["file"], e.strerror))
    return files


def _spec(qemu, manifest, files):
    return qemu.GuestSpec(argv=["/bin/sh", SCRIPT], memory_mb=manifest["memory_mb"], budget_s=manifest["budget_s"], files=files,
                          key=manifest["key"])


def _output(serial, result):
    """What the command printed: the serial text between init's start and the result line."""
    start = serial.rfind("boot: starting /sbin/init")
    text = serial[serial.find("\n", start) + 1:] if start >= 0 else serial
    end = text.find(result.group(0)) if result else -1
    text = text[:end] if end >= 0 else text
    return text.replace("\r\n", "\n").strip("\n")


MAX_BYTES = int(os.environ.get("COAL_BUNDLE_MAX_MB", "1024")) << 20      # a recording keeps its rr log: bundles are big


def _size(d):
    total = 0
    for base, _, names in os.walk(d):
        for n in names:
            try:
                total += os.path.getsize(os.path.join(base, n))
            except OSError:
                pass
    return total


def _prune(root, keep=KEEP, max_bytes=None):
    """Keeps the newest `keep` bundles and, whatever their number, at most max_bytes of them (the newest one always stays)."""
    max_bytes = MAX_BYTES if max_bytes is None else max_bytes
    dirs = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d) and os.path.basename(d) != "snapshots")
    for d in dirs[:-keep] if len(dirs) > keep else []:
        shutil.rmtree(d, ignore_errors=True)
    dirs = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d) and os.path.basename(d) != "snapshots")
    sizes = {d: _size(d) for d in dirs}
    total = sum(sizes.values())
    for d in dirs[:-1]:
        if total <= max_bytes:
            break
        shutil.rmtree(d, ignore_errors=True)
        total -= sizes[d]
    _prune_snapshots(root)


def _prune_snapshots(root, max_age_s=86400):
    """Fork snapshots (root/snapshots/<sha256>.bin) that no kept bundle names and that are older than a day."""
    used = set()
    for mf in glob.glob(os.path.join(root, "*", "manifest.json")):
        try:
            with open(mf) as f:
                used.add(json.load(f).get("snapshot_sha256"))
        except (OSError, ValueError):
            pass
    for f in glob.glob(os.path.join(root, "snapshots", "*.bin")):
        if os.path.basename(f)[:-4] not in used and time.time() - os.path.getmtime(f) > max_age_s:
            os.unlink(f)


def record_run(build_dir, command, files=None, seed=1, memory_mb=128, budget_s=120, dest=None):
    """Runs `command` (shell text) in a fresh guest under record and returns the bundle's manifest (with "dir").

    `files`: guest path -> bytes, put into the root image before the guest boots."""
    one_cpu_for_recording()
    qemu = _qemu()
    _check_paths(files or {})
    if SCRIPT in (files or {}):
        raise ToolError("refused guest path: %s is the command itself" % SCRIPT)
    kernel, disk = _images(build_dir)
    root = dest or bundle_root()
    os.makedirs(root, mode=0o700, exist_ok=True)
    name = time.strftime("%Y%m%d-%H%M%S") + "-" + hashlib.sha256(os.urandom(8)).hexdigest()[:6]
    d = os.path.join(root, name)
    os.mkdir(d, 0o700)                        # commands, files and output, perhaps with secrets in them
    os.mkdir(os.path.join(d, "inputs"))
    manifest = {"format": FORMAT, "kind": "run", "command": command, "seed": seed, "memory_mb": memory_mb, "budget_s": budget_s,
                "kernel_sha256": sha256_file(kernel), "disk_sha256": sha256_file(disk), "shift": qemu.DEFAULT_SHIFT,
                "key": qemu.new_key(), "files": sorted(files or {}), "created": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
    allfiles = {SCRIPT: command.encode(), **{p: bytes(b) for p, b in (files or {}).items()}}
    for i, (p, b) in enumerate(sorted(allfiles.items())):
        with open(os.path.join(d, "inputs", "%02d.bin" % i), "wb") as f:
            f.write(b)
    manifest["inputs"] = [{"path": p, "file": "inputs/%02d.bin" % i, "sha256": hashlib.sha256(b).hexdigest()}
                          for i, (p, b) in enumerate(sorted(allfiles.items()))]
    work = os.path.join(d, "record")
    r = qemu.run_guest(_spec(qemu, manifest, allfiles), kernel, disk, seed, mode="record", rrfile=os.path.join(d, "rr.bin"),
                       workdir=work, final_icount=True)
    out = _finish(manifest, d, work, r, qemu, "record")
    # A verification replay proves the recording replays before anybody relies on it.
    v = replay(build_dir, d)
    if not v["identical"]:
        out["error"] = "the recording does not replay: " + "; ".join(v["differences"])
        _write(d, out)
        raise ToolError("%s; bundle kept in %s" % (out["error"], d))
    out["result"]["qemu_icount_at_poweroff"] = v["icount"]       # informational: see replay()
    _prune(root)
    return out


def _finish(manifest, d, work, r, qemu, what):
    root_img = os.path.join(work, "root.img")
    if what == "record" and os.path.exists(root_img):
        manifest["root_sha256"] = sha256_file(root_img)
    if os.path.exists(root_img):
        os.unlink(root_img)                                   # 256 MiB of mostly holes: the inputs are enough to rebuild it
    for junk in ("qemu.pid", "mon.sock"):
        try:
            os.unlink(os.path.join(work, junk))
        except OSError:
            pass
    if r.verdict in ("PASS", "FAIL") and not r.from_init:
        r.verdict, r.detail = "CRASH", "init reported no result: the command ended the machine itself, or the kernel is from before December 2026 (call coal_build)"
    if r.verdict not in ("PASS", "FAIL") or r.exit_code is None:
        manifest["error"] = "%s: %s" % (r.verdict, r.detail)
        _write(d, manifest)
        raise ToolError("the %s run did not finish (%s %s); bundle kept in %s" % (what, r.verdict, r.detail, d))
    manifest["result"] = {"exit_code": r.exit_code, "guest_ns": r.guest_ns, "guest_insn": r.guest_insn,
                          "serial_sha256": hashlib.sha256(r.serial.encode("utf-8", "replace")).hexdigest(),
                          "output": _output(r.serial, qemu.find_result(r.serial, manifest["key"]))}
    _write(d, manifest)
    manifest["dir"] = d
    return manifest


def _write(d, manifest):
    with open(os.path.join(d, "manifest.json"), "w") as f:
        json.dump({k: v for k, v in manifest.items() if k != "dir"}, f, indent=2, sort_keys=True)
        f.write("\n")


def load(d):
    try:
        with open(os.path.join(d, "manifest.json")) as f:
            m = json.load(f)
    except (OSError, ValueError) as e:
        raise ToolError("not a replay bundle: %s (%s)" % (d, e))
    if m.get("format") != FORMAT:
        raise ToolError("bundle format %r is not supported (this gateway reads %d)" % (m.get("format"), FORMAT))
    missing = claims.missing_fields(m)
    if missing:
        raise ToolError("not a complete replay bundle: %s has no %s" % (d, ", ".join(missing)))
    m["dir"] = d
    return m


NOT_RUN = "(the manifest contradicts its own bundle, so nothing was replayed)"


def _check_recorded(m, d, log, digest):
    """The bundle's own copy of the console: it must be the one the manifest names, and it shows the options the guest was started
    with. Replaying with other options than the recording's can hang QEMU, so this comes first. A bundle without the copy goes on:
    the replayed console is compared in any case."""
    try:
        with open(os.path.join(d, log), "rb") as f:
            data = f.read()
    except OSError:
        return []
    text = data.decode("utf-8", "replace")
    out = [] if digest in (_sha(data), _sha(text.encode("utf-8", "replace"))) else ["%s: not the console whose hash the manifest gives" % log]
    return out + claims.check_boot(m, text, m.get("session_args", ""))


def replay(build_dir, d):
    """Replays a bundle and compares. Returns {"identical": bool, "differences": [...], "output": str, "guest_ns": int}.

    The instruction count that is compared is the guest's own: in icount mode the guest clock is the instruction counter
    (guest_ns >> shift), read by init when the command ends, so it is exact and the same on every replay. QEMU's counter
    at power-off (query-replay, "icount") is returned too but not compared: the vCPU runs on for up to one translation
    block after the power-off request before the main loop pauses it, so that reading moves by about 15000 instructions
    between replays of the same log."""
    qemu = _qemu()
    m = load(d)
    if m.get("kind") == "session":
        return replay_session(build_dir, d)
    if not re.fullmatch(r"[0-9a-f]{32}", str(m.get("key"))):
        raise ToolError("cannot replay: the bundle has no key for its result line (made before December 2026): record the command again")
    if "result" not in m:
        raise ToolError("the bundle has no recorded result (%s)" % m.get("error", "the recording did not finish"))
    kernel, disk = _images(build_dir)
    problems = []
    if sha256_file(kernel) != m["kernel_sha256"]:
        problems.append("the kernel is not the one the bundle was recorded with")
    if sha256_file(disk) != m["disk_sha256"]:
        problems.append("the disk image is not the one the bundle was recorded with")
    if m.get("shift") != qemu.DEFAULT_SHIFT:
        problems.append("the bundle was recorded with a clock shift of %r, this gateway replays %d" % (m.get("shift"), qemu.DEFAULT_SHIFT))
    if problems:
        raise ToolError("cannot replay: " + "; ".join(problems) + " (a bundle replays only against the same build)")
    files = _read_inputs(m, d)
    wrong = claims.check_run_inputs(m, files, SCRIPT) + _check_recorded(
        m, d, os.path.join("record", "serial.log"), m["result"]["serial_sha256"])
    if wrong:
        return {"identical": False, "differences": wrong + [NOT_RUN], "output": "", "guest_ns": 0, "guest_insn": 0, "icount": None,
                "not_checked": claims.not_checked(m), "dir": d}
    work = tempfile.mkdtemp(prefix="coal-replay-")
    try:
        r = qemu.run_guest(_spec(qemu, m, files), kernel, disk, m["seed"], mode="replay", rrfile=os.path.join(d, "rr.bin"),
                           workdir=work, final_icount=True)
        got = {"exit_code": r.exit_code if r.from_init else None, "guest_ns": r.guest_ns,        # only init can say it, not the bundle's author
               "serial_sha256": hashlib.sha256(r.serial.encode("utf-8", "replace")).hexdigest()}
        got["guest_insn"] = r.guest_insn
        got["output"] = _output(r.serial, qemu.find_result(r.serial, m["key"]))
        want = m["result"]
        diffs = [claims.differs(k, want.get(k), got[k]) for k in got if want.get(k) != got[k]]
        diffs += claims.check_result_lines(r.serial, m["key"])
        if not r.from_init:
            diffs.append("exit_code: init reported none in the replay (the command ended the machine itself, or the kernel is from before December 2026)")
        root_img = os.path.join(work, "root.img")
        if "root_sha256" in m and os.path.exists(root_img) and sha256_file(root_img) != m["root_sha256"]:
            diffs.append("root_sha256: the root image made from the disk and the inputs is another one")
        if r.verdict not in ("PASS", "FAIL"):
            diffs.insert(0, "the replay did not finish: %s %s" % (r.verdict, r.detail))
        return {"identical": not diffs, "differences": diffs, "output": got["output"], "guest_ns": r.guest_ns,
                "guest_insn": r.guest_insn, "icount": r.icount, "not_checked": claims.not_checked(m), "dir": d}
    finally:
        shutil.rmtree(work, ignore_errors=True)


# --- sessions: several steps over the agent link, in one recording --------------------------------------------------

PIPE_BACKLOG_WARN = 512 << 10
SESSION_ARGS = "root=ram agentd.credit=1 coal.rr=1"     # credit: flow control for the serial link; rr: a 1 ms guest tick


def _session_qemu_args(qemu, d, mode, kernel, disk, memory_mb, seed, shift, args, link_wait=True, incoming=None, hold=True):
    """mode: record, replay, or base (icount without a log: the VM a fork snapshot is taken from; QEMU 8.2 cannot migrate out
    of a recording or a replaying VM). incoming: a snapshot file to start from; the
    guest then waits for QMP cont (hold), else QEMU starts it at the end of the load. A recording and its replay must do the same:
    see _replay_once."""
    mem = memory_mb + ((os.path.getsize(disk) + (1 << 20) - 1) >> 20)
    return [qemu.qemu_binary(), "-display", "none", "-m", str(mem), "-smp", "1", "-no-reboot", "-machine", "pc",
            "-kernel", kernel, "-append", "%s coal.seed=%d" % (args, seed), "-initrd", disk, "-rtc", qemu.RTC,
            "-serial", "file:" + os.path.join(d, "console.log"), "-serial", ("pipe:" + os.path.join(d, "link")) if mode == "record" else
            ("file:" + os.path.join(d, "link.out")) if mode == "replay" else        # what the guest sent is written again: see claims.py
            "unix:%s,server=on,wait=%s" % (os.path.join(d, "link.sock"), "on" if link_wait else "off"),
            "-nic", "none", "-accel", "tcg,thread=single",
            "-icount", ("shift=%d,sleep=on" % shift) if mode == "base" else "shift=%d,rr=%s,rrfile=%s" % (shift, mode, os.path.join(d, "rr.bin")),
            "-qmp", "unix:%s,server=on,wait=off" % os.path.join(d, "qmp.sock"), "-pidfile", os.path.join(d, "qemu.pid")] + (
            ["-incoming", "exec:cat " + shlex.quote(incoming)] if incoming else []) + (
            ["-S"] if incoming and hold else [])


def _sha(b):
    return hashlib.sha256(b).hexdigest()


def audit_lines(console_log):
    """The @@AGENTD lines of a console log as dicts: {"kind", "id", key: value ...}; "exec.done" ones carry a step's result."""
    out = []
    with open(console_log, errors="replace") as f:
        for line in f:
            if "@@AGENTD " not in line:
                continue
            parts = line.split("@@AGENTD ", 1)[1].split()
            if not parts:
                continue
            e = {"kind": parts[0]}
            for p in parts[1:]:
                if "=" in p:
                    k, v = p.split("=", 1)
                    e[k] = v
            out.append(e)
    return out


def _norm(entries):
    """The audit stream a session leaves, without the request ids (they only number the requests): [{kind, key: value ...}]."""
    return [{k: v for k, v in e.items() if k != "id"} for e in entries if e["kind"] not in ("hello",)]


def _expected_ok(expect, actual):
    """The host's expectations (kind + facts the guest must have seen) as an in-order subsequence of the guest's stream.
    Returns the differences."""
    diffs, pos = [], 0
    for want in expect:
        while pos < len(actual) and actual[pos]["kind"] != want["kind"]:
            pos += 1
        if pos >= len(actual):
            diffs.append("the guest has no %s line for %s" % (want["kind"], want.get("what", "a step")))
            break
        got = actual[pos]
        for k, v in want.items():
            if k != "what" and got.get(k) != v:
                diffs.append("%s (%s): %s is %s in the guest, %s on the host" % (want["kind"], want.get("what", ""), k, got.get(k), v))
        pos += 1
    return diffs


def _compare_steps(steps, audit, shift, reference=None):
    """Checks the guest's own account against the bundle. Recording (reference None): every step's expected entries must be in
    the guest's stream. Replay: the whole stream must equal the recorded one (kinds, hashes, sizes, guest clock).
    Returns (differences, instruction count at the end of every exec step)."""
    stream = _norm(audit)
    diffs = []
    if reference is None:
        expect = [e for st in steps for e in st["expect"]]
        diffs = _expected_ok(expect, stream)
    else:
        if len(stream) != len(reference):
            diffs.append("the guest left %d audit lines, the bundle has %d" % (len(stream), len(reference)))
        for n, (g, w) in enumerate(zip(stream, reference), 1):
            if g != w:
                diffs.append("audit line %d (%s) differs: guest %s, bundle %s" % (n, w["kind"], g, w))
                break
    return diffs, [int(a["ns"]) >> shift for a in audit if a["kind"] == "exec.done" and a.get("ns", "").isdigit()]


def _check_build(m, kernel, disk):
    problems = []
    if sha256_file(kernel) != m["kernel_sha256"]:
        problems.append("the kernel is not the one the bundle was recorded with")
    if sha256_file(disk) != m["disk_sha256"]:
        problems.append("the disk image is not the one the bundle was recorded with")
    if m.get("shift") != _qemu().DEFAULT_SHIFT:
        problems.append("the bundle was recorded with a clock shift of %r, this gateway replays %d" % (m.get("shift"), _qemu().DEFAULT_SHIFT))
    if m.get("session_args") != SESSION_ARGS:
        problems.append("the bundle was recorded with guest options %r, this gateway replays %r (rr tick %s ms)"
                        % (m.get("session_args"), SESSION_ARGS, m.get("rr_tick_ms")))
    if problems:
        raise ToolError("cannot replay: " + "; ".join(problems) + " (a bundle replays only against the same build)")


def _cont(sock, proc, timeout=60):
    """Waits for a guest that is loading a snapshot (-incoming) to be running; continues it if it came up paused. True when it runs."""
    from .vmfork import Qmp
    end = time.monotonic() + timeout
    while time.monotonic() < end and proc.poll() is None:
        q = None
        try:
            q = Qmp(sock, timeout=10.0)
            st = q.cmd("query-status")
            if st.get("running"):                              # -incoming without -S starts the guest by itself once the load is done
                return True
            if st.get("status") in ("paused", "prelaunch"):
                q.cmd("cont")
                return True
        except Exception:                                   # noqa: BLE001 - not up yet / still loading
            pass
        finally:
            if q is not None:
                q.s.close()
        time.sleep(0.2)
    return False


WARP_TIMER = b"\x05\x17timer/icount/warp_timer"         # this subsection of QEMU's migration stream: marker, length of the name, name


def _disarm_warp_timer(path):
    """Takes the armed clock-warp timer out of a snapshot. True when it was armed (nearly always: the guest was idle).

    QEMU loads it armed, and while the loaded guest is held it fires against a stopped clock: every turn of QEMU's main loop then
    writes clock events into the log, as many as the host has time for before the cont. A replay reads one set per turn. If it is
    held for more turns than the recording was, it can read past them and fire the timer while the guest is not running. QEMU then
    drops the warp and with it the clock reading that the log has next, which nobody else takes: the replay stands still for good.
    Without the timer nothing is logged before the cont, and QEMU arms it again when the guest runs. The guest loses at most the
    1 ms of idle time that had begun."""
    with open(path, "r+b") as f:
        data = f.read()
        at = data.rfind(WARP_TIMER) + len(WARP_TIMER)          # the last one: guest memory, which may hold the same bytes, comes first
        if at < len(WARP_TIMER) or data[at:at + 4] != b"\0\0\0\1":
            raise ToolError("the snapshot has no clock-warp timer that this gateway knows: another QEMU than 8.2?")
        armed = data[at + 4:at + 20] != b"\xff" * 16
        f.seek(at + 4)
        f.write(b"\xff" * 16)                                 # vm_clock_warp_start and the timer's expiry, both -1: not armed
    return armed


def snapshot_file(root, sha):
    return os.path.join(root, "snapshots", sha + ".bin")


class Session:
    """One guest recorded while an agent talks to it: every step goes over the real agent link (serial COM2, flow-controlled
    by agentd's credit events), the QEMU log holds the link input, and agentd's audit lines on the console make the steps
    verifiable in a replay, which has no host to talk to: each finished step leaves its id, the sha256 of its command, its
    exit code, byte counts and sha256 of stdout and stderr, and the guest clock (the instruction count, shifted)."""

    def __init__(self, build_dir, dest=None, memory_mb=256, seed=1, late_connect=None, mode="record", snapshot=None):
        if mode == "record":
            one_cpu_for_recording()
        self.qemu = _qemu()
        self.kernel, self.disk = _images(build_dir)
        self.build_dir = build_dir
        root = dest or bundle_root()
        os.makedirs(root, mode=0o700, exist_ok=True)
        self.dir = os.path.join(root, "session-" + time.strftime("%Y%m%d-%H%M%S") + "-" + hashlib.sha256(os.urandom(8)).hexdigest()[:6])
        os.mkdir(self.dir, 0o700)                 # what a bundle holds, and the QMP socket, is for this user only
        self.manifest = {"format": FORMAT, "kind": "session", "seed": seed, "memory_mb": memory_mb,
                         "kernel_sha256": sha256_file(self.kernel), "disk_sha256": sha256_file(self.disk),
                         "shift": self.qemu.DEFAULT_SHIFT, "session_args": SESSION_ARGS, "rr_tick_ms": 1, "link": "ttyS1",
                         "steps": [], "created": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
        self.mode = mode                          # "record", or "base" (see fork_session)
        self.snapshot = snapshot                  # a fork snapshot to start from: {"file", "sha256", "hello", "parent", "after_step"}
        if snapshot:
            self.manifest["snapshot_sha256"] = snapshot["sha256"]
            self.manifest["start"] = "cont"                   # the guest was held until the snapshot had loaded: see _replay_once
            self.manifest["snapshot_hello"] = snapshot["hello"]
            self.manifest["parent"] = {"bundle": snapshot["parent"], "after_step": snapshot["after_step"]}
            self.manifest["memory_mb"] = snapshot["memory_mb"]
            self.manifest["seed"] = snapshot["seed"]
        self.ctx = None                           # ContextMounts, once a host directory is mounted
        self.proc = self.slot = self.client = None
        self.late_connect = late_connect          # test hook: the old behaviour, connect this many seconds after QEMU started (no wait=on)
        self.root = root

    def start(self, timeout=120):
        from .agent import AgentClient
        from .transport import parse_address
        try:
            from testkit import slots
            self.slot = slots.acquire("recorded session")
        except ImportError:
            self.slot = None
        m = self.manifest
        args = _session_qemu_args(self.qemu, self.dir, self.mode, self.kernel, self.disk, m["memory_mb"], m["seed"], m["shift"],
                                  SESSION_ARGS, link_wait=self.late_connect is None,
                                  incoming=self.snapshot["file"] if self.snapshot else None)
        from .transport import make_pipe_link
        pipe_fds = make_pipe_link(os.path.join(self.dir, "link")) if self.mode == "record" else None
        self.proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=open(os.path.join(self.dir, "qemu.out"), "w"),
                                     stderr=subprocess.STDOUT, start_new_session=True, env=qemu_env())
        sock = os.path.join(self.dir, "link.sock")
        end = time.monotonic() + 30
        while pipe_fds is None and not os.path.exists(sock) and time.monotonic() < end:
            if self.proc.poll() is not None:
                self._abort()
                raise ToolError("QEMU exited at start; see %s/qemu.out" % self.dir)
            time.sleep(0.05)
        # The link chardev is created with wait=on when recording: QEMU does not start the guest until the host has connected, so
        # the connection is not an event that lands somewhere in the guest's run (a recording with the client connecting
        # mid-boot replayed wrongly about one time in five).
        if self.late_connect is not None:
            time.sleep(self.late_connect)
        if pipe_fds is not None:
            from .transport import PipeTransport
            tr = PipeTransport(os.path.join(self.dir, "link"), pipe_fds)
            tr.alive = lambda: self.proc.poll() is None
            self.client = AgentClient(tr)
        else:
            self.client = AgentClient(parse_address("unix:" + sock))
        self.client.transport.credit = 12
        end = time.monotonic() + 30
        while True:
            try:
                self.client.connect()
                break
            except OSError:
                if time.monotonic() > end or self.proc.poll() is not None:
                    self._abort()
                    raise ToolError("cannot connect to the recorded guest's link")
                time.sleep(0.05)
        if self.snapshot:                       # agentd is already running in the snapshot: no hello; the guest starts at cont
            self.client.hello = dict(self.snapshot["hello"])
            self._cont()
        # agentd announces itself (hello) when it starts; input sent before that is lost (the kernel resets the UART)
        end = time.monotonic() + (timeout if self.late_connect is None else 3.0)
        while not self.snapshot and not self.client.hello and time.monotonic() < end:
            if self.proc.poll() is not None:
                break
            time.sleep(0.05)
        if not self.client.hello and self.late_connect is None:
            self._abort()
            raise ToolError("agentd did not announce itself on the recorded link")
        try:
            self.client.request("ping", timeout=timeout)
        except ToolError:
            self._abort()
            raise ToolError("agentd did not answer on the recorded link")

    def _cont(self, timeout=60):
        if not _cont(os.path.join(self.dir, "qmp.sock"), self.proc, timeout):
            self._abort()
            raise ToolError("the snapshot did not load: see %s/qemu.out" % self.dir)

    def take_snapshot(self, path, timeout=300):
        """Base mode: migrates the (idle) guest to a file and stops QEMU. Returns the file's sha256."""
        from .vmfork import Qmp
        q = Qmp(os.path.join(self.dir, "qmp.sock"), timeout=30.0)
        try:
            q.cmd("migrate", uri="exec:cat > " + shlex.quote(path))
            end = time.monotonic() + timeout
            while True:
                st = q.cmd("query-migrate").get("status")
                if st == "completed":
                    break
                if st == "failed" or time.monotonic() > end or self.proc.poll() is not None:
                    raise ToolError("the snapshot migration %s: see %s/qemu.out" % (st, self.dir))
                time.sleep(0.3)
        finally:
            q.s.close()
        self._quit()
        self._abort()
        self.proc = None
        _disarm_warp_timer(path)
        return sha256_file(path)

    def mount_context(self, path, name, allow=(), exclude=()):
        """Mounts a host directory (inside the gateway's allowlisted context roots) as /ctx/<name> in the guest: a manifest tree
        of lazy files, fetched file by file when the guest opens them. The manifest is kept in the bundle (context-<name>.json) and its
        root hash is in the guest's audit stream (ctx.mounted), so a replay knows which host state the session ran against."""
        from . import context
        if self.client is None:
            raise ToolError("the session is not started")
        if self.ctx is None:
            self.ctx = context.ContextMounts(self.client)
            self.ctx.audit_path = os.path.join(self.dir, "context-writeback.jsonl")
        info = self.ctx.mount(path, name, allow, exclude)
        mt = self.ctx.mounts[name]
        with open(os.path.join(self.dir, "context-%s.json" % name), "w") as f:
            json.dump({"name": name, "root_id": info["root_id"], "entries": mt.manifest["entries"]}, f, separators=(",", ":"))
        expect = [{"kind": "ctx.mounted", "root": info["root_id"]}]
        if context.is_git(mt.manifest["entries"]):                        # the mount's own write, before any of the agent's
            expect.append({"kind": "fs.write", "path": _sha(context.GITCONFIG.encode()), "data": _sha(context.GITCONFIG_B64.encode())})
        self._step("ctx.mount", "mount %s as /ctx/%s (root %s)" % (os.path.basename(path.rstrip("/")), name, info["root_id"][:12]),
                   expect, name=name, root_id=info["root_id"])
        self.manifest.setdefault("context", []).append({k: info[k] for k in ("name", "root_id", "entries", "files", "bytes", "denied", "skipped")})
        return info

    def context_status(self, name):
        if self.ctx is None or name not in self.ctx.mounts:
            raise ToolError("no context mount named %s in this session" % name)
        return self.ctx.status(name)

    def _quit(self, wait_s=60):
        """Asks QEMU to quit and waits for it to finish. The rr log is written by the quitting process; killing it before it has
        finished leaves the log cut short (a replay then stops with "Missing character write event"). Returns a note for the
        manifest when something went wrong."""
        from .vmfork import Qmp
        note = ""
        for attempt in range(5):
            q = None
            try:
                q = Qmp(os.path.join(self.dir, "qmp.sock"), timeout=10.0)
                q.cmd("quit")
                note = ""
                break
            except Exception as e:                           # noqa: BLE001 - QEMU closes the socket as it quits
                note = "quit attempt %d: %s" % (attempt + 1, e)
                if self.proc.poll() is not None:
                    break
                time.sleep(1)
            finally:
                if q is not None:
                    q.s.close()
        try:
            self.proc.wait(timeout=wait_s)
        except subprocess.TimeoutExpired:
            note += "; QEMU still running %d s after quit" % wait_s
        return note

    def _abort(self):
        if self.client:
            self.client.close()
            self.client = None
        if self.proc and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()
        if self.slot:
            self.slot.release()
            self.slot = None

    def run(self, command, timeout_s=60):
        """One exec step. Returns the agent's answer (exit_code, stdout, stderr)."""
        if self.client is None:
            raise ToolError("the session is not started")
        r = self._request("exec", {"op": "exec", "command": command, "cmd_sha256": _sha(command.encode())},
                          [{"kind": "exec", "cmd": _sha(command.encode())}], timeout=timeout_s + 30, cmd=command, timeout_ms=timeout_s * 1000)
        out, err = r["stdout"]["text"], r["stderr"]["text"]
        ob, eb = out.encode(), err.encode()
        step = {"i": len(self.manifest["steps"]) + 1, "op": "exec", "command": command, "cmd_sha256": _sha(command.encode()),
                "exit_code": r["exit_code"], "cwd": r.get("cwd"), "stdout": out, "stderr": err,
                "out_bytes": r["stdout"].get("bytes_total", len(ob)), "err_bytes": r["stderr"].get("bytes_total", len(eb))}
        if step["out_bytes"] == len(ob):                       # not cut short: the hash can be checked
            step["stdout_sha256"] = _sha(ob)
        if step["err_bytes"] == len(eb):
            step["stderr_sha256"] = _sha(eb)
        d = {"kind": "exec.done", "what": "step %d" % step["i"], "exit": str(step["exit_code"]), "cmd": step["cmd_sha256"],
             "out": str(step["out_bytes"]), "err": str(step["err_bytes"])}
        if "stdout_sha256" in step:
            d["osha"] = step["stdout_sha256"]
        if "stderr_sha256" in step:
            d["esha"] = step["stderr_sha256"]
        step["expect"] = [{"kind": "exec", "what": "step %d" % step["i"], "cmd": step["cmd_sha256"]}, d]
        self.manifest["steps"].append(step)
        return {"step": step["i"], "exit_code": r["exit_code"], "stdout": out, "stderr": err}

    def _request(self, op, step, expect, timeout=15.0, **fields):
        """One request of a step. When it fails, the step is kept with its error: the guest did receive the request, and a replay
        compares every request with the steps."""
        try:
            return self.client.request(op, timeout=timeout, **fields)
        except ToolError as e:
            step = dict(step, error=str(e))
            if not isinstance(e, AgentError):                    # the guest's answer, if one came later, was not waited for
                step["no_answer"] = True
            self._step(step.pop("op"), step.pop("what", None), expect, **step)
            raise

    def _step(self, op, what, expect, **extra):
        step = {"i": len(self.manifest["steps"]) + 1, "op": op, "expect": expect}
        if what is not None:
            step["what"] = what
        step.update(extra)
        for e in expect:
            e["what"] = "step %d" % step["i"]
        self.manifest["steps"].append(step)
        return step

    def write_file(self, path, data, mode=0o644, append=False):
        """Stores data in the guest by fs.write (chunked as the gateway does). Each chunk leaves a request line with the sha256 of
        its data field and a .done line, so the replay verifies the upload."""
        import base64
        if self.client is None:
            raise ToolError("the session is not started")
        chunk = self.client.hello.get("fs_chunk", 4096) if hasattr(self.client, "hello") else 4096
        expect = []
        step = {"what": "write %s (%d bytes)" % (path, len(data)), "path": path, "bytes": len(data), "content_sha256": _sha(data), "mode": mode,
                "append": append, "content_b64": base64.b64encode(data).decode()}
        for i in range(0, max(len(data), 1), chunk):
            piece = data[i:i + chunk]
            b64 = base64.b64encode(piece).decode()
            more = i + chunk < len(data)
            req = {"kind": "fs.write", "path": _sha(path.encode()), "data": _sha(b64.encode()), "dlen": str(len(b64))}
            if append:
                req["append"] = "1"
            if more:
                req["more"] = "1"
            r = self._request("fs.write", dict(step, op="fs.write"), expect + [req], timeout=60, path=path, mode=mode, append=append, more=more, data=b64)
            if r.get("written") != len(piece):
                raise ToolError("fs.write stored %s of %d bytes" % (r.get("written"), len(piece)))
            expect += [req, {"kind": "fs.write.done", "ok": "1"}]
        self._step("fs.write", step.pop("what"), expect, **step)
        return {"step": len(self.manifest["steps"]), "bytes": len(data)}

    def spawn(self, command):
        """Starts a background job. Its exit shows up as a job.exit audit line (exit code)."""
        sent = {"kind": "spawn", "cmd": _sha(command.encode())}
        r = self._request("spawn", {"op": "spawn", "what": "spawn %s" % command, "command": command}, [dict(sent)], cmd=command)
        n = self._step("spawn", "spawn %s" % command, [sent, {"kind": "spawn.done", "ok": "1"}],
                       command=command, job_id=r["job_id"])
        return {"step": n["i"], "job_id": r["job_id"]}

    def signal(self, job_id, sig=15):
        what, sent = "signal %d to job %d" % (sig, job_id), {"kind": "job.signal", "job": str(job_id), "sig": str(sig)}
        self._request("job.signal", {"op": "job.signal", "what": what, "job_id": job_id, "sig": sig}, [dict(sent)], job_id=job_id, sig=sig)
        n = self._step("job.signal", what,
                       [sent, {"kind": "job.signal.done", "ok": "1"}],
                       job_id=job_id, sig=sig)
        return {"step": n["i"]}

    def wait_job(self, job_id, timeout_s=60):
        """Waits for a background job to end (not a mutating step: the exit shows on its job.exit line)."""
        r = self.client.request("job.wait", timeout=timeout_s + 10, job_id=job_id, wait_ms=timeout_s * 1000)
        return r

    def end(self):
        """Closes the recording, then replays it once to prove it replays. Returns the manifest."""
        from .vmfork import Qmp
        if self.proc is None:
            raise ToolError("the session is not started")
        time.sleep(0.5)
        for c in self.manifest.get("context", []):                 # what the guest fetched: kept with the manifest of the mount
            try:
                st = self.ctx.status(c["name"])
                c["fetched"], c["fetched_bytes"] = st.get("fetched", []), st.get("fetched_bytes", 0)
            except ToolError as e:
                c["fetched_error"] = str(e)
        if self.ctx is not None:
            if self.ctx.errors:
                self.manifest["context_errors"] = list(self.ctx.errors)
            if self.ctx.writebacks:                              # what was written to the host, by whom, from which reviewed diff
                self.manifest["context_writeback"] = list(self.ctx.writebacks)
            self.ctx.close()
        note = self._quit()
        self._abort()
        self.proc = None
        if note:
            self.manifest["quit_note"] = note
        m = self.manifest
        con = os.path.join(self.dir, "console.log")
        with open(con, "rb") as f:
            m["console_sha256"] = _sha(f.read())
        audit = audit_lines(con)
        m["audit_lines"] = len(audit)
        m["audit"] = _norm(audit)                             # the reference a replay must reproduce
        done = [a for a in audit if a["kind"] == "exec.done"]
        for st, a in zip([x for x in m["steps"] if x["op"] == "exec"], done):   # the guest's account, kept with each step
            if a.get("ns", "").isdigit():
                st["end_ns"] = int(a["ns"])
                st["end_insn"] = int(a["ns"]) >> m["shift"]
        diffs, _ = _compare_steps(m["steps"], audit, m["shift"])
        if diffs:                                            # the guest and the host disagree about what a step was
            m["error"] = "the guest's audit lines disagree with the steps: " + "; ".join(diffs)
            _write(self.dir, m)
            raise ToolError("%s; bundle kept in %s" % (m["error"], self.dir))
        _write(self.dir, m)
        v = replay_session(self.build_dir, self.dir)
        if not v["identical"]:
            m["error"] = "the recording does not replay: " + "; ".join(v["differences"])
            backlog = getattr(getattr(self.client, "transport", None), "backlog", 0)
            if backlog > PIPE_BACKLOG_WARN:        # the host fell far behind reading the guest's output: the FIFO may have filled
                m["error"] += " (the host reader was %d bytes behind on the link FIFO; a full FIFO makes QEMU retry the write at a host-dependent time)" % backlog
            _write(self.dir, m)
            raise ToolError("%s; bundle kept in %s" % (m["error"], self.dir))
        if v.get("stalls"):                                    # never hidden: the verifying replay was restarted
            m["replay_stalls"] = v["stalls"]
            _write(self.dir, m)
            print("recorder: the verifying replay of %s was restarted %d time(s) (QEMU idle-replay stall)" % (self.dir, v["stalls"]), file=sys.stderr)
        m["dir"] = self.dir
        _prune(self.root)
        return m


REPLAY_TIMEOUT = 900          # one replay attempt, seconds
REPLAY_STALL_S = 90           # no instruction executed for this long: QEMU's replay has stopped (see _replay_once)
REPLAY_ATTEMPTS = 3


def _replay_icount(sock):
    """The replayed instruction count, or None when QEMU does not answer."""
    from .vmfork import Qmp
    q = None
    try:
        q = Qmp(sock, timeout=5.0)
        out = q.cmd("human-monitor-command", **{"command-line": "info replay"})
        m = re.search(r"instruction count = (\d+)", out or "")
        return int(m.group(1)) if m else None
    except Exception:                                       # noqa: BLE001
        return None
    finally:
        if q is not None:
            q.s.close()


def _idlest_cpu():
    """The CPU, of those we may use, that did least in the last tenth of a second; None when that cannot be told."""
    def busy():
        out = {}
        with open("/proc/stat") as f:
            for line in f:
                w = line.split()
                if w[0].startswith("cpu") and w[0] != "cpu":
                    out[int(w[0][3:])] = sum(map(int, w[1:4])) + sum(map(int, w[6:9]))         # not idle, not iowait
        return out
    try:
        mine = os.sched_getaffinity(0)
        first = busy()
        time.sleep(0.1)
        return min((n - first.get(cpu, 0), cpu) for cpu, n in busy().items() if cpu in mine)[1]
    except (OSError, ValueError, AttributeError):
        return None


def _on_one_cpu():
    """A preexec_fn that keeps a replaying QEMU on one CPU. Its vCPU thread and its main loop take turns at every event of the log and
    never work at the same time, so on two CPUs most of the wall time goes into waking each other up."""
    cpu = _idlest_cpu()

    def pin():
        try:
            os.sched_setaffinity(0, {cpu})
        except OSError:
            pass
    return pin if cpu is not None else None


def _replay_once(args, rep, snap):
    """One replay of a recording. Returns "done", "snapshot" (did not load), "timeout" or "stalled".

    QEMU 8.2 could stop a replay from a snapshot before its first instruction: 0 % CPU, the instruction count not moving, nothing sent
    to QEMU gets it going. The cause was in the snapshot, not in the log: see _disarm_warp_timer. Children of a snapshot from before
    that fix can still stop, if this replay is held for longer than the recording was. The watch on the instruction count stays for
    them and for what we have not seen: a replay that has not moved for REPLAY_STALL_S seconds is killed and tried again, and the
    result says how often. Recordings that do not say how they were started ("start" in the manifest) are tried both ways."""
    with open(os.path.join(rep, "qemu.out"), "w") as out:               # the child keeps its own copy of the descriptor
        p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=out, stderr=subprocess.STDOUT,
                             start_new_session=True, preexec_fn=_on_one_cpu(), env=qemu_env())
    sock = os.path.join(rep, "qmp.sock")
    try:
        if snap and not _cont(sock, p):
            return "snapshot"
        start = time.monotonic()
        last, last_move = None, time.monotonic()
        while p.poll() is None:
            now = time.monotonic()
            if now - start > REPLAY_TIMEOUT:
                return "timeout"
            n = _replay_icount(sock)
            if n is not None and n != last:
                last, last_move = n, now
            elif now - last_move > REPLAY_STALL_S:
                return "stalled"
            try:
                p.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
        return "done"
    finally:
        if p.poll() is None:
            p.kill()
        p.wait()


def replay_session(build_dir, d):
    """Replays a session bundle with no host at all. Compares the console byte for byte and, step by step, the guest's
    audit lines (command hash, exit code, output hashes and sizes, guest clock) with the manifest."""
    qemu = _qemu()
    m = load(d)
    if "console_sha256" not in m:
        raise ToolError("the bundle has no recorded result (%s)" % m.get("error", "the recording did not finish"))
    kernel, disk = _images(build_dir)
    _check_build(m, kernel, disk)
    wrong = claims.check_session_inputs(m, d) + _check_recorded(m, d, "console.log", m["console_sha256"])
    if wrong:
        return {"identical": False, "differences": wrong + [NOT_RUN], "steps": [], "not_checked": claims.not_checked(m), "dir": d}
    work = tempfile.mkdtemp(prefix="coal-replay-")
    try:
        rep = os.path.join(work, "r")
        os.makedirs(rep)
        shutil.copy(os.path.join(d, "rr.bin"), os.path.join(rep, "rr.bin"))
        snap = None
        if m.get("snapshot_sha256"):                          # a child of a fork: starts from the snapshot, which is shared by its siblings
            snap = snapshot_file(os.path.dirname(os.path.abspath(d)), m["snapshot_sha256"])
            if not os.path.exists(snap):
                raise ToolError("cannot replay: the snapshot %s of this branch is not in %s" % (m["snapshot_sha256"][:12], os.path.dirname(snap)))
            if sha256_file(snap) != m["snapshot_sha256"]:
                raise ToolError("cannot replay: the snapshot file %s is not the one the bundle was recorded from" % snap)
        def args(attempt):
            hold = m.get("start") == "cont" or attempt % 2 == 1
            return _session_qemu_args(qemu, rep, "replay", kernel, disk, m["memory_mb"], m["seed"], m["shift"], m["session_args"], incoming=snap, hold=hold)
        slot = None
        try:
            from testkit import slots
            slot = slots.acquire("session replay")
        except ImportError:
            pass
        try:
            stalls = 0
            for attempt in range(REPLAY_ATTEMPTS):
                for n in ("console.log", "qemu.out", "link.out"):               # a retry starts from the same files as the first try
                    try:
                        os.unlink(os.path.join(rep, n))
                    except OSError:
                        pass
                res = _replay_once(args(attempt), rep, snap)
                if res != "stalled":
                    break
                stalls += 1
            if res == "snapshot":
                return {"identical": False, "differences": ["the snapshot did not load in the replay: see qemu.out"], "steps": [], "dir": d}
            if res in ("stalled", "timeout"):
                return {"identical": False, "stalls": stalls, "steps": [], "dir": d,
                        "differences": ["the replay did not finish in %d s" % REPLAY_TIMEOUT if res == "timeout" else
                                        "the replay stopped making progress %d times (QEMU 8.2 idle-replay stall; no instructions executed for %d s)" % (stalls, REPLAY_STALL_S)]}
        finally:
            if slot:
                slot.release()
        con = os.path.join(rep, "console.log")
        with open(con, "rb") as f:
            sha = _sha(f.read())
        diffs = []
        if sha != m["console_sha256"]:
            diffs.append("console_sha256: console output differs (recorded %s, replayed %s)" % (m["console_sha256"][:12], sha[:12]))
        audit = audit_lines(con)
        sd, ends = _compare_steps(m["steps"], audit, m["shift"], m.get("audit"))
        diffs += sd
        if m.get("audit_lines", len(audit)) != len(audit):
            diffs.append("audit_lines: the manifest says %s, the replay left %d" % (m["audit_lines"], len(audit)))
        notes = claims.not_checked(m)
        diffs += claims.check_steps(m["steps"], audit, claims.replies(os.path.join(rep, "link.out")), m["shift"], claims.git_mounts(m, d), notes) or \
            ["expect: " + x for x in _compare_steps(m["steps"], audit, m["shift"])[0]]
        return {"identical": not diffs, "differences": diffs, "dir": d, "guest_insn": ends[-1] if ends else 0, "stalls": stalls,
                "not_checked": notes,
                "steps": [{"i": st["i"], "op": st["op"], "command": claims.describe(st), "error": st.get("error"),
                           "exit_code": st.get("exit_code"), "stdout": st.get("stdout", ""), "stderr": st.get("stderr", ""),
                           "end_insn": st.get("end_insn")} for st in m["steps"]]}
    finally:
        shutil.rmtree(work, ignore_errors=True)


# --- branches: fork a recorded session -----------------------------------------------------------------------------------

def _plain(entries):
    """An audit stream without request ids and guest clocks: what a re-execution of the same steps must also leave."""
    return [{k: v for k, v in e.items() if k not in ("id", "ns")} for e in entries if e["kind"] != "hello"]


def fork_session(build_dir, parent_dir, after_step=None, timeout=600):
    """Makes a snapshot of the guest as it was after step `after_step` (default: the last) of a recorded session, to start any
    number of child sessions from (Session(..., snapshot=...)); each child is its own recording whose bundle names the parent,
    the snapshot's hash and holds only its own steps.

    QEMU 8.2 cannot migrate out of a VM that records or replays (it asserts in replay_save_clock / replay_read_clock), so the
    snapshot comes from a VM that runs the parent's steps again under icount without a log ("base"). That is a second
    execution, not the recorded one: the guest's audit lines of the re-execution (everything but the guest clock) must equal
    the parent's up to that step, otherwise the fork is refused. Steps that need the host's data are re-run from the bundle
    (uploads are kept in the manifest). Jobs are re-run too, but a job that ends at a different moment gives a different audit
    order and is refused: fork after the jobs have ended."""
    m = load(parent_dir)
    if m.get("kind") != "session" or "console_sha256" not in m:
        raise ToolError("%s is not a finished session bundle" % parent_dir)
    if m.get("context") and any(st["op"] == "ctx.mount" for st in (m["steps"] if after_step is None else m["steps"][:after_step])):
        raise ToolError("this session mounted host context; forking it needs the mount re-run from the stored manifest (not built yet)")
    steps = m["steps"] if after_step is None else m["steps"][:after_step]
    if after_step is not None and not 0 <= after_step <= len(m["steps"]):
        raise ToolError("the session has %d steps, cannot fork after step %s" % (len(m["steps"]), after_step))
    kernel, disk = _images(build_dir)
    _check_build(m, kernel, disk)
    root = os.path.dirname(os.path.abspath(parent_dir))
    os.makedirs(os.path.join(root, "snapshots"), mode=0o700, exist_ok=True)
    work = tempfile.mkdtemp(prefix="coal-fork-")
    base = None
    try:
        import base64
        base = Session(build_dir, dest=work, mode="base", memory_mb=m["memory_mb"], seed=m["seed"])
        base.start()
        for st in steps:
            if st.get("no_answer"):
                raise ToolError("the host stopped waiting for step %d (%s): cannot fork after it" % (st["i"], st["error"]))
            try:
                if st["op"] == "exec":
                    base.run(st["command"])
                elif st["op"] == "fs.write":
                    if "content_b64" not in st:
                        raise ToolError("step %d wrote a file but the bundle did not keep its content: cannot fork this bundle" % st["i"])
                    base.write_file(st["path"], base64.b64decode(st["content_b64"]), mode=st.get("mode", 0o644), append=st.get("append", False))
                elif st["op"] == "spawn":
                    base.spawn(st["command"])
                elif st["op"] == "job.signal":
                    base.signal(st["job_id"], st["sig"])
            except AgentError:
                if "error" not in st:                          # the audit lines below tell whether it failed the same way
                    raise
        time.sleep(0.5)
        got = _plain(audit_lines(os.path.join(base.dir, "console.log")))
        want = _plain(audit_lines_of(m))[:len(got)]
        bad = next((n for n, (g, w) in enumerate(zip(got, want), 1) if g != w), None)
        if bad is None and len(got) != len(want):
            bad = min(len(got), len(want)) + 1
        if bad is not None:
            raise ToolError("the re-execution of the parent's steps does not match its audit (line %d: %s vs %s): not forking"
                            % (bad, got[bad - 1] if bad <= len(got) else None, want[bad - 1] if bad <= len(want) else None))
        hello = dict(base.client.hello)
        tmp = os.path.join(root, "snapshots", "tmp-%s.bin" % os.path.basename(work))
        sha = base.take_snapshot(tmp)
        final = snapshot_file(root, sha)
        if os.path.exists(final):
            os.unlink(tmp)
        else:
            os.replace(tmp, final)
        return {"file": final, "sha256": sha, "hello": hello, "parent": os.path.basename(os.path.abspath(parent_dir)),
                "after_step": len(steps), "memory_mb": m["memory_mb"], "seed": m["seed"]}
    finally:
        if base is not None and base.proc is not None:
            base._abort()
        shutil.rmtree(work, ignore_errors=True)


def audit_lines_of(m):
    """The audit stream of a session manifest as audit_lines() dicts (the manifest keeps it without ids, which is enough here)."""
    return [dict(e) for e in m["audit"]]
