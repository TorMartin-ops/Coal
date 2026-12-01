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
import shutil
import sys
import tempfile
import time

from .errors import ToolError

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
    kernel = os.path.join(build_dir, "kernel.bin")
    for name in ("disk.pristine.img", "disk.img"):
        disk = os.path.join(build_dir, name)
        if os.path.exists(disk):
            break
    else:
        raise ToolError("no disk image in %s; build first" % build_dir)
    if not os.path.exists(kernel):
        raise ToolError("no kernel.bin in %s; build first" % build_dir)
    return kernel, disk


def _spec(qemu, manifest, files):
    return qemu.GuestSpec(argv=["/bin/sh", SCRIPT], memory_mb=manifest["memory_mb"], budget_s=manifest["budget_s"], files=files)


def _output(serial):
    """What the command printed: the serial text between init's start and the result line."""
    start = serial.rfind("boot: starting /sbin/init")
    text = serial[serial.find("\n", start) + 1:] if start >= 0 else serial
    end = text.find("@@COALTEST")
    text = text[:end] if end >= 0 else text
    return text.replace("\r\n", "\n").strip("\n")


def _prune(root, keep=KEEP):
    dirs = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d))
    for d in dirs[:-keep] if len(dirs) > keep else []:
        shutil.rmtree(d, ignore_errors=True)


def record_run(build_dir, command, files=None, seed=1, memory_mb=128, budget_s=120, dest=None):
    """Runs `command` (shell text) in a fresh guest under record and returns the bundle's manifest (with "dir").

    `files`: guest path -> bytes, put into the root image before the guest boots."""
    qemu = _qemu()
    kernel, disk = _images(build_dir)
    root = dest or bundle_root()
    os.makedirs(root, exist_ok=True)
    name = time.strftime("%Y%m%d-%H%M%S") + "-" + hashlib.sha256(os.urandom(8)).hexdigest()[:6]
    d = os.path.join(root, name)
    os.makedirs(os.path.join(d, "inputs"))
    manifest = {"format": FORMAT, "kind": "run", "command": command, "seed": seed, "memory_mb": memory_mb, "budget_s": budget_s,
                "kernel_sha256": sha256_file(kernel), "disk_sha256": sha256_file(disk), "shift": qemu.DEFAULT_SHIFT,
                "files": sorted(files or {}), "created": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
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
    if r.verdict not in ("PASS", "FAIL") or r.exit_code is None:
        manifest["error"] = "%s: %s" % (r.verdict, r.detail)
        _write(d, manifest)
        raise ToolError("the %s run did not finish (%s %s); bundle kept in %s" % (what, r.verdict, r.detail, d))
    manifest["result"] = {"exit_code": r.exit_code, "guest_ns": r.guest_ns, "guest_insn": r.guest_insn,
                          "serial_sha256": hashlib.sha256(r.serial.encode("utf-8", "replace")).hexdigest(),
                          "output": _output(r.serial)}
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
    m["dir"] = d
    return m


def replay(build_dir, d):
    """Replays a bundle and compares. Returns {"identical": bool, "differences": [...], "output": str, "guest_ns": int}.

    The instruction count that is compared is the guest's own: in icount mode the guest clock is the instruction counter
    (guest_ns >> shift), read by init when the command ends, so it is exact and the same on every replay. QEMU's counter
    at power-off (query-replay, "icount") is returned too but not compared: the vCPU runs on for up to one translation
    block after the power-off request before the main loop pauses it, so that reading moves by about 15000 instructions
    between replays of the same log."""
    qemu = _qemu()
    m = load(d)
    if "result" not in m:
        raise ToolError("the bundle has no recorded result (%s)" % m.get("error", "the recording did not finish"))
    kernel, disk = _images(build_dir)
    problems = []
    if sha256_file(kernel) != m["kernel_sha256"]:
        problems.append("the kernel is not the one the bundle was recorded with")
    if sha256_file(disk) != m["disk_sha256"]:
        problems.append("the disk image is not the one the bundle was recorded with")
    if problems:
        raise ToolError("cannot replay: " + "; ".join(problems) + " (a bundle replays only against the same build)")
    files = {}
    for i in m["inputs"]:
        with open(os.path.join(d, i["file"]), "rb") as f:
            files[i["path"]] = f.read()
    work = tempfile.mkdtemp(prefix="coal-replay-")
    try:
        r = qemu.run_guest(_spec(qemu, m, files), kernel, disk, m["seed"], mode="replay", rrfile=os.path.join(d, "rr.bin"),
                           workdir=work, final_icount=True)
        got = {"exit_code": r.exit_code, "guest_ns": r.guest_ns,
               "serial_sha256": hashlib.sha256(r.serial.encode("utf-8", "replace")).hexdigest()}
        got["guest_insn"] = r.guest_insn
        want = m["result"]
        diffs = ["%s: recorded %r, replayed %r" % (k, want[k], got[k]) for k in got if want.get(k) != got[k]]
        if r.verdict not in ("PASS", "FAIL"):
            diffs.insert(0, "the replay did not finish: %s %s" % (r.verdict, r.detail))
        return {"identical": not diffs, "differences": diffs, "output": _output(r.serial), "guest_ns": r.guest_ns,
                "guest_insn": r.guest_insn, "icount": r.icount, "dir": d}
    finally:
        shutil.rmtree(work, ignore_errors=True)
