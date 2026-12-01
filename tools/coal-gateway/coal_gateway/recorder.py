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
import subprocess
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
    dirs = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d))
    for d in dirs[:-keep] if len(dirs) > keep else []:
        shutil.rmtree(d, ignore_errors=True)
    dirs = sorted(d for d in glob.glob(os.path.join(root, "*")) if os.path.isdir(d))
    sizes = {d: _size(d) for d in dirs}
    total = sum(sizes.values())
    for d in dirs[:-1]:
        if total <= max_bytes:
            break
        shutil.rmtree(d, ignore_errors=True)
        total -= sizes[d]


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
    if m.get("kind") == "session":
        return replay_session(build_dir, d)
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


# --- sessions: several steps over the agent link, in one recording --------------------------------------------------

SESSION_ARGS = "root=ram agentd.credit=1 coal.rr=1"     # credit: flow control for the serial link; rr: a 1 ms guest tick


def _session_qemu_args(qemu, d, mode, kernel, disk, memory_mb, seed, shift, args, link_wait=True):
    mem = memory_mb + ((os.path.getsize(disk) + (1 << 20) - 1) >> 20)
    return [qemu.qemu_binary(), "-display", "none", "-m", str(mem), "-smp", "1", "-no-reboot", "-machine", "pc",
            "-kernel", kernel, "-append", "%s coal.seed=%d" % (args, seed), "-initrd", disk, "-rtc", qemu.RTC,
            "-serial", "file:" + os.path.join(d, "console.log"), "-serial", "unix:%s,server=on,wait=%s" % (os.path.join(d, "link.sock"), "on" if mode == "record" and link_wait else "off"),
            "-nic", "none", "-accel", "tcg,thread=single",
            "-icount", "shift=%d,rr=%s,rrfile=%s" % (shift, mode, os.path.join(d, "rr.bin")),
            "-qmp", "unix:%s,server=on,wait=off" % os.path.join(d, "qmp.sock"), "-pidfile", os.path.join(d, "qemu.pid")]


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
    if m.get("session_args") != SESSION_ARGS:
        problems.append("the bundle was recorded with guest options %r, this gateway replays %r (rr tick %s ms)"
                        % (m.get("session_args"), SESSION_ARGS, m.get("rr_tick_ms")))
    if problems:
        raise ToolError("cannot replay: " + "; ".join(problems) + " (a bundle replays only against the same build)")


class Session:
    """One guest recorded while an agent talks to it: every step goes over the real agent link (serial COM2, flow-controlled
    by agentd's credit events), the QEMU log holds the link input, and agentd's audit lines on the console make the steps
    verifiable in a replay, which has no host to talk to: each finished step leaves its id, the sha256 of its command, its
    exit code, byte counts and sha256 of stdout and stderr, and the guest clock (the instruction count, shifted)."""

    def __init__(self, build_dir, dest=None, memory_mb=256, seed=1, late_connect=None):
        self.qemu = _qemu()
        self.kernel, self.disk = _images(build_dir)
        self.build_dir = build_dir
        root = dest or bundle_root()
        os.makedirs(root, exist_ok=True)
        self.dir = os.path.join(root, "session-" + time.strftime("%Y%m%d-%H%M%S") + "-" + hashlib.sha256(os.urandom(8)).hexdigest()[:6])
        os.makedirs(self.dir)
        self.manifest = {"format": FORMAT, "kind": "session", "seed": seed, "memory_mb": memory_mb,
                         "kernel_sha256": sha256_file(self.kernel), "disk_sha256": sha256_file(self.disk),
                         "shift": self.qemu.DEFAULT_SHIFT, "session_args": SESSION_ARGS, "rr_tick_ms": 1, "link": "ttyS1",
                         "steps": [], "created": time.strftime("%Y-%m-%dT%H:%M:%S%z")}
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
        args = _session_qemu_args(self.qemu, self.dir, "record", self.kernel, self.disk, m["memory_mb"], m["seed"], m["shift"],
                                  SESSION_ARGS, link_wait=self.late_connect is None)
        self.proc = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=open(os.path.join(self.dir, "qemu.out"), "w"),
                                     stderr=subprocess.STDOUT, start_new_session=True)
        sock = os.path.join(self.dir, "link.sock")
        end = time.monotonic() + 30
        while not os.path.exists(sock) and time.monotonic() < end:
            if self.proc.poll() is not None:
                self._abort()
                raise ToolError("QEMU exited at start; see %s/qemu.out" % self.dir)
            time.sleep(0.05)
        # The link chardev is created with wait=on when recording: QEMU does not start the guest until the host has connected, so
        # the connection is not an event that lands somewhere in the guest's run (a recording with the client connecting
        # mid-boot replayed wrongly about one time in five).
        if self.late_connect is not None:
            time.sleep(self.late_connect)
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
        # agentd announces itself (hello) when it starts; input sent before that is lost (the kernel resets the UART)
        end = time.monotonic() + (timeout if self.late_connect is None else 3.0)
        while not self.client.hello and time.monotonic() < end:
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
        r = self.client.request("exec", timeout=timeout_s + 30, cmd=command, timeout_ms=timeout_s * 1000)
        out, err = r["stdout"]["text"], r["stderr"]["text"]
        ob, eb = out.encode(), err.encode()
        step = {"i": len(self.manifest["steps"]) + 1, "op": "exec", "command": command, "cmd_sha256": _sha(command.encode()),
                "exit_code": r["exit_code"], "stdout": out, "stderr": err,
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

    def _step(self, op, what, expect, **extra):
        step = {"i": len(self.manifest["steps"]) + 1, "op": op, "what": what, "expect": expect}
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
        for i in range(0, max(len(data), 1), chunk):
            piece = data[i:i + chunk]
            b64 = base64.b64encode(piece).decode()
            more = i + chunk < len(data)
            req = {"kind": "fs.write", "path": _sha(path.encode()), "data": _sha(b64.encode()), "dlen": str(len(b64))}
            if append:
                req["append"] = "1"
            if more:
                req["more"] = "1"
            r = self.client.request("fs.write", timeout=60, path=path, mode=mode, append=append, more=more, data=b64)
            if r.get("written") != len(piece):
                raise ToolError("fs.write stored %s of %d bytes" % (r.get("written"), len(piece)))
            expect += [req, {"kind": "fs.write.done", "ok": "1"}]
        self._step("fs.write", "write %s (%d bytes)" % (path, len(data)), expect, path=path, bytes=len(data),
                   content_sha256=_sha(data))
        return {"step": len(self.manifest["steps"]), "bytes": len(data)}

    def spawn(self, command):
        """Starts a background job. Its exit shows up as a job.exit audit line (exit code)."""
        r = self.client.request("spawn", cmd=command)
        n = self._step("spawn", "spawn %s" % command, [{"kind": "spawn", "cmd": _sha(command.encode())}, {"kind": "spawn.done", "ok": "1"}],
                       command=command, job_id=r["job_id"])
        return {"step": n["i"], "job_id": r["job_id"]}

    def signal(self, job_id, sig=15):
        self.client.request("job.signal", job_id=job_id, sig=sig)
        n = self._step("job.signal", "signal %d to job %d" % (sig, job_id),
                       [{"kind": "job.signal", "job": str(job_id), "sig": str(sig)}, {"kind": "job.signal.done", "ok": "1"}],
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
            _write(self.dir, m)
            raise ToolError("%s; bundle kept in %s" % (m["error"], self.dir))
        m["dir"] = self.dir
        _prune(self.root)
        return m


def replay_session(build_dir, d):
    """Replays a session bundle with no host at all. Compares the console byte for byte and, step by step, the guest's
    audit lines (command hash, exit code, output hashes and sizes, guest clock) with the manifest."""
    qemu = _qemu()
    m = load(d)
    if "console_sha256" not in m:
        raise ToolError("the bundle has no recorded result (%s)" % m.get("error", "the recording did not finish"))
    kernel, disk = _images(build_dir)
    _check_build(m, kernel, disk)
    work = tempfile.mkdtemp(prefix="coal-replay-")
    try:
        rep = os.path.join(work, "r")
        os.makedirs(rep)
        shutil.copy(os.path.join(d, "rr.bin"), os.path.join(rep, "rr.bin"))
        args = _session_qemu_args(qemu, rep, "replay", kernel, disk, m["memory_mb"], m["seed"], m["shift"], m["session_args"])
        slot = None
        try:
            from testkit import slots
            slot = slots.acquire("session replay")
        except ImportError:
            pass
        try:
            p = subprocess.Popen(args, stdin=subprocess.DEVNULL, stdout=open(os.path.join(rep, "qemu.out"), "w"),
                                 stderr=subprocess.STDOUT, start_new_session=True)
            try:
                p.wait(timeout=900)
            except subprocess.TimeoutExpired:
                p.kill()
                p.wait()
                return {"identical": False, "differences": ["the replay did not finish in 900 s"], "steps": [], "dir": d}
        finally:
            if slot:
                slot.release()
        con = os.path.join(rep, "console.log")
        with open(con, "rb") as f:
            sha = _sha(f.read())
        diffs = []
        if sha != m["console_sha256"]:
            diffs.append("console output differs (recorded %s, replayed %s)" % (m["console_sha256"][:12], sha[:12]))
        sd, ends = _compare_steps(m["steps"], audit_lines(con), m["shift"], m.get("audit"))
        diffs += sd
        return {"identical": not diffs, "differences": diffs, "dir": d, "guest_insn": ends[-1] if ends else 0,
                "steps": [{"i": st["i"], "op": st["op"], "command": st.get("command", st.get("what", "")),
                           "exit_code": st.get("exit_code"), "stdout": st.get("stdout", ""), "stderr": st.get("stderr", ""),
                           "end_insn": st.get("end_insn")} for st in m["steps"]]}
    finally:
        shutil.rmtree(work, ignore_errors=True)
