"""What a replay bundle claims, held against what its replay showed.

The replay of a recording proves something only about the recording. The manifest beside it is text that anybody can edit, so every
field of it that a reader would believe is compared here with the replayed guest: its console (agentd's @@AGENTD lines), and for a
session its half of the agent link, which QEMU writes again during a replay, byte for byte. What cannot be compared is named in the
result ("not_checked"), and a field that nobody knows is a difference, not something to pass over.

Every function returns a list of differences, "field: the manifest says X, the replay Y"."""
import base64
import hashlib
import json
import os
import re

from . import context
from .errors import AgentError
from .frames import Decoder, FrameError

# Kept for the reader; no replay can tell whether they are true.
INFORMATIONAL = ("created", "parent", "snapshot_hello", "context_errors", "context_writeback", "quit_note", "replay_stalls", "error")
COMMON = {"format", "kind", "seed", "memory_mb", "kernel_sha256", "disk_sha256", "shift", "dir"}
TOP = {"run": COMMON | {"command", "budget_s", "files", "inputs", "root_sha256", "result", "key", "created", "error"},
       "session": COMMON | {"session_args", "rr_tick_ms", "link", "steps", "snapshot_sha256", "start", "context", "console_sha256",
                            "audit_lines", "audit"} | set(INFORMATIONAL)}
RESULT = {"exit_code", "guest_ns", "guest_insn", "serial_sha256", "output", "qemu_icount_at_poweroff"}
# Of one mount: what follows from the stored manifest of the directory, and what only the recorder knew.
CONTEXT = {"name", "root_id", "entries", "files", "bytes"}
CONTEXT_NOTES = ("denied", "skipped", "fetched", "fetched_bytes", "fetched_error")
STEP = {"exec": {"command", "cmd_sha256", "exit_code", "stdout", "stderr", "out_bytes", "err_bytes", "stdout_sha256", "stderr_sha256",
                 "cwd", "end_ns", "end_insn"},
        "fs.write": {"what", "path", "bytes", "content_sha256", "mode", "append", "content_b64"},
        "spawn": {"what", "command", "job_id"},
        "job.signal": {"what", "job_id", "sig"},
        "ctx.mount": {"what", "name", "root_id"}}
# Requests that change the guest: each belongs to a step (ctx.mounted stands for the requests of one mount).
REQUESTS = {"exec", "spawn", "cancel", "job.signal", "job.release", "fs.write", "fs.mkdir", "fs.remove", "ctx.mounted"}
OPTIONS = re.compile(r"\] boot: options: (.*)")
MEMORY = re.compile(r"\] mem: .*")


def sha(data):
    return hashlib.sha256(data.encode("utf-8", "replace") if isinstance(data, str) else data).hexdigest()


def differs(field, claimed, seen):
    def short(v):
        text = repr(v)
        return text if len(text) <= 120 else text[:117] + "..."
    return "%s: the manifest says %s, the replay %s" % (field, short(claimed), short(seen))


def unknown_fields(m, known, where=""):
    return ["%s%s: a replay knows no such field, so nothing stands behind it" % (where, k) for k in sorted(set(m) - known)]


def missing_fields(m):
    need = ["seed", "memory_mb", "kernel_sha256", "disk_sha256", "shift"]
    need += ["steps"] if m.get("kind") == "session" else ["command", "budget_s", "inputs"]
    return [k for k in need if k not in m] + ["result.%s" % k for k in ("exit_code", "guest_ns", "serial_sha256") if "result" in m and k not in m["result"]]


def not_checked(m):
    out = [k for k in INFORMATIONAL if k in m]
    if m.get("snapshot_sha256"):
        out.append("seed")                          # used when the parent booted, not when the snapshot was loaded
    if "qemu_icount_at_poweroff" in m.get("result", {}):
        out.append("result.qemu_icount_at_poweroff")          # differs by a translation block from one replay to the next
    for c in m.get("context", []):
        out += ["context %s: %s" % (c.get("name"), k) for k in CONTEXT_NOTES if k in c]
    if m.get("kind") == "session":
        out += ["step %d: the mounted directory's name on the host" % st["i"] for st in m["steps"] if st.get("op") == "ctx.mount"]
        out += ["step %d: the host stopped waiting, its error is not the guest's" % st["i"] for st in m["steps"] if st.get("no_answer")]
    return out


# --- before the replay: the claims about its inputs --------------------------------------------------------------------


def boot_options(log):
    """The kernel's options and its memory line as a recorded console shows them (the first ones: nothing else has run yet)."""
    o, mem = OPTIONS.search(log), MEMORY.search(log)
    return o.group(1).split() if o else None, mem.group(0) if mem else None


def check_boot(m, log, args):
    """The guest options a manifest claims against the line the kernel printed when the recording was made."""
    words = boot_options(log)[0]
    if words is None:
        return []
    want = {"coal.seed": ("seed", str(m.get("seed")))}
    if m.get("kind") != "session":
        want["coal.budget"] = ("budget_s", str(m.get("budget_s")))
    if m.get("kind") != "session" and " key=%s" % m.get("key") not in log:
        return [differs("key", m.get("key"), "another one")]
    seen = dict(w.split("=", 1) for w in words if "=" in w)
    out = [differs(name, value, seen.get(key)) for key, (name, value) in want.items() if seen.get(key) != value]
    for w in args.split():
        if w not in words:
            out.append(differs("session_args", w, " ".join(words)))
    return out


def check_run_inputs(m, files, script):
    """A single command: the manifest's own words against the input files that the replayed guest gets."""
    out = unknown_fields(m, TOP["run"]) + unknown_fields(m["result"], RESULT, "result.")
    for i in m["inputs"]:
        out += unknown_fields(i, {"path", "file", "sha256"}, "inputs: ")
        if sha(files[i["path"]]) != i.get("sha256"):
            out.append("inputs: %s is not the file the manifest names (sha256)" % i["path"])
    command = files.get(script)
    if command is None or m.get("command", "").encode() != command:
        out.append(differs("command", m.get("command"), None if command is None else command.decode("utf-8", "replace")))
    given = sorted(p for p in files if p != script)
    if m.get("files", given) != given or len(files) != len(m["inputs"]):
        out.append(differs("files", m.get("files"), given))
    return out


def check_session_inputs(m, d):
    out = unknown_fields(m, TOP["session"])
    for field, value in (("rr_tick_ms", 1), ("link", "ttyS1"), ("start", "cont")):
        if m.get(field, value) != value:
            out.append(differs(field, m[field], value))
    mounts = [(st.get("name"), st.get("root_id")) for st in m["steps"] if st.get("op") == "ctx.mount"]
    claimed = [(c.get("name"), c.get("root_id")) for c in m.get("context", [])]
    if claimed != mounts:
        out.append(differs("context", claimed, mounts))
    for c in m.get("context", []):
        out += unknown_fields(c, CONTEXT | set(CONTEXT_NOTES), "context %s: " % c.get("name"))
    for n, (name, root) in enumerate(mounts):
        try:
            entries = mounted_tree(d, name)
            seen = context.root_id(entries)
            files = [e["size"] for e in entries if e["type"] == "file"]
        except (OSError, ValueError, KeyError, TypeError) as e:
            seen = "nothing readable (%s)" % e
        if seen != root:
            out.append(differs("context-%s.json" % name, root, seen))
        elif claimed == mounts:
            c = m["context"][n]
            out += [differs("context %s: %s" % (name, k), c[k], v) for k, v in (("entries", len(entries)), ("files", len(files)), ("bytes", sum(files)))
                    if k in c and c[k] != v]
    return out


def mounted_tree(d, name):
    """The entries of a mounted directory as the bundle in `d` keeps them."""
    with open(os.path.join(d, "context-%s.json" % os.path.basename(str(name)))) as f:
        return json.load(f)["entries"]


# --- after the replay ----------------------------------------------------------------------------------------------------


def check_result_lines(serial, key):
    """Init prints the only line with the key of the run. A second one was printed by a command whose author knew the key."""
    n = len(re.findall(r"@@COALTEST [^\r\n]* key=%s\b" % re.escape(key), serial))
    return [] if n == 1 else ["result: the replay has %d lines with the key of the run, not one: the command prints result lines of its own" % n]


def replies(path):
    """agentd's answers on a replayed link: request id -> [reply, ...]."""
    out, decoder = {}, Decoder()
    try:
        with open(path, "rb") as f:
            for msg in decoder.feed(f.read()):
                if "event" not in msg:
                    out.setdefault(str(msg.get("id")), []).append(msg)
    except (OSError, FrameError):
        pass                                        # the steps then miss their answers, and say so
    return out


def describe(st):
    """One line about a step, made of the fields that check_steps compares."""
    op = st.get("op")
    if op == "exec":
        return st.get("command", "")
    if op == "fs.write":
        return "write %s (%s bytes)" % (st.get("path"), st.get("bytes"))
    if op == "spawn":
        return "spawn %s" % st.get("command")
    if op == "job.signal":
        return "signal %s to job %s" % (st.get("sig"), st.get("job_id"))
    if op == "ctx.mount":
        return "mount /ctx/%s (root %s)" % (st.get("name"), str(st.get("root_id"))[:12])
    return str(op)


class _Steps:
    """Walks the steps of a manifest along the requests that the replayed guest received."""

    def __init__(self, steps, audit, answers, shift, git, notes):
        self.notes = notes
        self.steps, self.audit, self.answers, self.shift, self.git = steps, audit, answers, shift, git
        self.requests = [e for e in audit if e["kind"] in REQUESTS]
        self.pos, self.out, self.at = 0, [], ""

    def differs(self, field, claimed, seen):
        if claimed != seen:
            self.out.append(differs(self.at + field, claimed, seen))

    def hashed(self, field, claimed, digest):
        """The guest leaves only the hash of what it was sent."""
        if sha(claimed) != digest:
            self.differs(field, claimed, "one with sha256 %s" % digest)

    def lines(self, kind, rid):
        return [e for e in self.audit if e["kind"] == kind and e.get("id") == rid]

    def one(self, found, what):
        """The only element of `found`; a program in the guest that writes a second one is caught here."""
        if len(found) != 1:
            self.out.append("%sthe replay has %d %s, not one" % (self.at, len(found), what))
        return found[0] if len(found) == 1 else None

    def answer(self, st, rid):
        """The guest's answer to a request when it succeeded, as the step also claims; else None, and the errors are compared."""
        if st.get("no_answer"):
            for r in self.answers.get(rid, []):                 # the host may say so of a command that failed: name what the guest said
                said = ("exit code %s" % r.get("exit_code") if "exit_code" in r else "ok") if r.get("ok") else str(AgentError(r.get("error")))
                self.notes.append("%sthe guest did answer: %s" % (self.at, said))
            return None
        r = self.one(self.answers.get(rid, []), "answers to it")
        if r is None:
            return None
        failed = None if r.get("ok") else str(AgentError(r.get("error")))
        self.differs("error", st.get("error"), failed)
        return r if r.get("ok") and "error" not in st else None

    def run(self):
        for n, st in enumerate(self.steps, 1):
            self.at = "step %d: " % n
            op = st.get("op")
            self.differs("i", st.get("i"), n)
            if op not in STEP:
                self.out.append("%sop: a replay knows no step %r" % (self.at, op))
                return self.out
            self.out += unknown_fields(st, STEP[op] | {"i", "op", "expect", "error", "no_answer"}, self.at)
            kind = "ctx.mounted" if op == "ctx.mount" else op
            e = self.requests[self.pos] if self.pos < len(self.requests) else {"kind": "nothing more"}
            if e["kind"] != kind:
                self.differs("op", op, e["kind"])
                return self.out                     # the two lists have come apart: the rest would only repeat it
            self.pos += 1
            getattr(self, "step_" + op.replace(".", "_"))(st, e)
        for e in self.requests[self.pos:]:
            self.out.append("steps: the replayed guest also ran %s (request %s), which is no step of the manifest" % (e["kind"], e.get("id")))
        return self.out

    def step_exec(self, st, e):
        self.hashed("command", st.get("command", ""), e.get("cmd"))
        self.differs("cmd_sha256", st.get("cmd_sha256"), e.get("cmd"))
        r = self.answer(st, e.get("id"))
        if r is None:
            for k in ("exit_code", "stdout", "stderr"):
                self.differs(k, st.get(k), None)
            return
        done = self.one(self.lines("exec.done", e.get("id")), "exec.done lines for it")
        self.differs("exit_code", st.get("exit_code"), r.get("exit_code"))
        if "cwd" in st:
            self.differs("cwd", st["cwd"], r.get("cwd"))
        for name, short, digest in (("stdout", "out", "osha"), ("stderr", "err", "esha")):
            self.differs(name, st.get(name), r.get(name, {}).get("text"))
            if done:
                self.differs(short + "_bytes", str(st.get(short + "_bytes")), done.get(short))
                self.differs(name + "_sha256", st.get(name + "_sha256", done.get(digest)), done.get(digest))
        if done:
            self.differs("exit_code", str(st.get("exit_code")), done.get("exit"))
            ns = int(done["ns"]) if done.get("ns", "").isdigit() else 0
            self.differs("end_ns", st.get("end_ns", ns), ns)
            self.differs("end_insn", st.get("end_insn", ns >> self.shift), ns >> self.shift)

    def step_spawn(self, st, e):
        self.hashed("command", st.get("command", ""), e.get("cmd"))
        self.differs("what", st.get("what"), describe(st))
        r = self.answer(st, e.get("id"))
        if r is not None:
            self.differs("job_id", st.get("job_id"), r.get("job_id"))

    def step_job_signal(self, st, e):
        self.differs("job_id", str(st.get("job_id")), e.get("job"))
        self.differs("sig", str(st.get("sig")), e.get("sig"))
        self.differs("what", st.get("what"), describe(st))
        self.answer(st, e.get("id"))

    def step_ctx_mount(self, st, e):
        self.differs("root_id", st.get("root_id"), e.get("root"))
        end = self.one(self.lines("ctx.end", e.get("id")), "ctx.end lines for it")
        if end:
            self.hashed("name", str(st.get("name")), end.get("cmd"))
        tail = " as /ctx/%s (root %s)" % (st.get("name"), str(st.get("root_id"))[:12])
        if not str(st.get("what")).endswith(tail):              # what stands before it is the directory's name on the host
            self.differs("what", st.get("what"), "mount ..." + tail)
        if st.get("name") in self.git:                          # the gateway's own write, which is no step
            after = self.requests[self.pos] if self.pos < len(self.requests) else {}
            if (after.get("kind"), after.get("path"), after.get("data")) == ("fs.write", sha(context.GITCONFIG), sha(context.GITCONFIG_B64)):
                self.pos += 1
            else:
                self.out.append("%sthe directory is a git repository, and the gateway's own %s is not what followed" % (self.at, context.GITCONFIG))

    def step_fs_write(self, st, e):
        """An upload is one or more requests, each with the hash of its piece in base64."""
        try:
            data = base64.b64decode(st.get("content_b64", ""), validate=True)
        except ValueError:
            data = b""
        self.differs("bytes", st.get("bytes"), len(data))
        self.differs("content_sha256", st.get("content_sha256"), sha(data))
        self.differs("what", st.get("what"), describe(st))
        parts = [e]
        while parts[-1].get("more") == "1" and not self._refused(parts[-1]) and self.pos < len(self.requests) \
                and self.requests[self.pos]["kind"] == "fs.write":
            parts.append(self.requests[self.pos])
            self.pos += 1
        at = 0
        for p in parts:
            self.hashed("path", str(st.get("path")), p.get("path"))
            self.differs("append", bool(st.get("append")), p.get("append") == "1")
            if "mode" in p:
                self.differs("mode", str(st.get("mode")), p["mode"])
            piece = next((d for d in (data[at:at + n] for n in self._sizes(p)) if sha(base64.b64encode(d)) == p.get("data")), None)
            if piece is None:
                self.out.append("%scontent_b64: not the data that the guest was sent (request %s)" % (self.at, p.get("id")))
                break
            at += len(piece)
        else:
            if self.answer(st, parts[-1].get("id")) is not None:
                self.differs("bytes", len(data), at)

    def _refused(self, e):
        return any(not r.get("ok") for r in self.answers.get(e.get("id"), []))

    @staticmethod
    def _sizes(e):
        n = int(e["dlen"]) // 4 * 3 if e.get("dlen", "").isdigit() else 0
        return [max(n - k, 0) for k in range(3)]


def git_mounts(m, d):
    """The names of the mounts of a session whose directory is a git repository, by the manifests in the bundle `d`."""
    return {c["name"] for c in m.get("context", []) if context.is_git(mounted_tree(d, c["name"]))}


def check_steps(steps, audit, answers, shift, git=(), notes=None):
    """The steps of a session against the replayed guest: which requests it received, in which order, and what it answered.
    `audit`: its @@AGENTD lines with their ids; `answers`: see replies(); `git`: see git_mounts().
    `notes`: a list that gets what a reader should know and is no difference."""
    return _Steps(steps, audit, answers, shift, git, [] if notes is None else notes).run()
