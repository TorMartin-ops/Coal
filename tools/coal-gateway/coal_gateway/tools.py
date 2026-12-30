"""The Coal tools: one table of (name, schema, function), shared by every transport.

A tool function takes the call context and its arguments and returns text, or (text, data) when it
also has structured content. Failures are ToolError. Nothing here knows about JSON-RPC, HTTP or tasks.
"""
import base64
import binascii
import collections
import json
import os
import re
import threading
import time

from .errors import AgentError, ToolError
from .frames import Base64, Raw, data_of, read_fields
from .guide import GUIDE
from . import context, hostfiles, recorder
from .machine import default_memory_mb, summarize_build

READ_CHUNK = 96 * 1024         # fallback when agentd has not said its fs_chunk yet


def _window():
    """$COAL_FS_WINDOW: chunk requests of one transfer in flight, 1..64 (default 4; 1 waits for each reply)."""
    try:
        return max(1, min(64, int(os.environ.get("COAL_FS_WINDOW", "4"))))
    except ValueError:
        return 4


WINDOW = _window()
MAX_READ = 4 * 1024 * 1024     # default cap for an in-chat read; save_to has no cap
LONG_RUN_MS = 30000            # an explicit coal_run timeout above this makes it a task
JOB_HANDLE = re.compile(r"j([0-9a-f]{8})-(\d{1,9})")


class Call:
    """What a tool function may use: the machine, the run it belongs to and a cancellation flag."""

    def __init__(self, machine, run_id, cancel=None, who=None):
        self.machine = machine
        self.run_id = run_id
        self.who = who or "run %s" % run_id             # the MCP client (name, version) and run that made the call, for audit records
        self.cancel = cancel or threading.Event()

    def agent(self):
        return self.machine.need_agent()


COMMON_PROPS = {                 # arguments of every tool, taken out by the dispatcher (mcp.py)
    "workspace_id": {"type": "string", "description": "The VM to act on: a child from coal_fork, or a child of a child (default: the main VM, named by coal_status)."},
    "run_id": {"type": "string", "description": "Name of the run this call belongs to; every call of a run is logged together (default: this session's run)."}}
SYNONYMS = {"cwd": ("dir", "directory", "workdir", "working_dir", "working_directory"),      # names that no likeness finds
            "path": ("file", "filename", "file_path"), "command": ("cmd", "script", "shell"),
            "content": ("text", "data", "contents"), "url": ("uri", "link")}


def closest_name(name, known):
    """The accepted argument that `name` most likely stands for, or None: the same with or without a unit (timeout, timeout_ms),
    a usual other name, or the most alike."""
    low = name.lower().replace("-", "_")
    for k in known:
        if low == k or low in SYNONYMS.get(k, ()) or k.startswith(low + "_") or low.startswith(k + "_"):
            return k
    import difflib                                   # only for a mistake: ~1 MiB of a gateway process
    stem = low.rsplit("_", 1)[0] + "_"
    near = [k for k in known if k.startswith(stem)] or difflib.get_close_matches(low, known, 1, 0.6)
    return near[0] if near else None


class Tool:
    def __init__(self, name, description, props, required, annotations, fn, task=None):
        self.name = name
        self.description = description
        self.props = props
        self.required = required
        self.annotations = annotations
        self.fn = fn
        self.task = task               # None, "always", or a function of the arguments

    def runs_as_task(self, args):
        return self.task == "always" or (callable(self.task) and self.task(args))

    def check_names(self, args):
        """Refuses an argument the tool does not have: ignored, `timeout` or `working_dir` would run the command with the default
        and report success."""
        known = list(self.props) + [k for k in COMMON_PROPS if k not in self.props]
        unknown = [k for k in args if k not in known]
        if not unknown:
            return
        hints = []
        for k in unknown:
            near = closest_name(k, known)
            hints.append("unknown argument %s%s" % (json.dumps(k), "; did you mean %s?" % near if near else "."))
        raise ToolError("%s: %s Nothing was done. Accepted: %s" % (self.name, " ".join(hints), ", ".join(known)))

    def listing(self):
        props = dict(self.props)
        for k, v in COMMON_PROPS.items():
            props.setdefault(k, dict(v))
        schema = {"type": "object", "properties": props, "required": list(self.required),
                  "additionalProperties": False}
        return {"name": self.name, "title": self.annotations["title"], "description": self.description,
                "inputSchema": schema, "annotations": self.annotations}


TOOLS = []
BY_NAME = {}


def tool(name, description, props=None, required=(), title=None, read_only=False, destructive=False,
         idem=False, task=None):
    def register(fn):
        ann = {"title": title or name, "readOnlyHint": read_only, "destructiveHint": destructive,
               "idempotentHint": idem, "openWorldHint": False}
        t = Tool(name, description, props or {}, required, ann, fn, task)
        TOOLS.append(t)
        BY_NAME[name] = t
        return fn
    return register


# --- argument helpers -------------------------------------------------------------

def _int(args, key, default, lo, hi):
    v = args.get(key, default)
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        raise ToolError("%s must be a number" % key)
    return max(lo, min(hi, int(v)))


def _opt_int(args, key, lo, hi):
    return None if args.get(key) is None else _int(args, key, 0, lo, hi)


def _str(args, key, required=True):
    v = args.get(key)
    if v is None and not required:
        return None
    if not isinstance(v, str) or (required and v == ""):
        raise ToolError("%s must be a non-empty string" % key)
    return v


def _env(call, args):
    env = args.get("env")
    if env is None:
        return None
    if not isinstance(env, dict) or not all(isinstance(k, str) and isinstance(v, str) for k, v in env.items()):
        raise ToolError("env must be an object of string values")
    if "" in env:
        raise ToolError("env has an entry without a name. Nothing was run")
    most = call.agent().hello.get("env_max")
    if most is None:                                    # an older agentd: it drops what is over 16 entries or 2048 bytes, and says nothing
        if len(env) > 16 or sum(len(k.encode()) + len(v.encode()) + 2 for k, v in env.items()) > 2048:
            raise ToolError("env has more than the agentd of this disk image takes (16 entries, 2 KiB). Nothing was run. Put them in a file "
                            "that the command reads (. /tmp/env.sh), or make a new image with coal_reset")
    elif len(env) > most:
        raise ToolError("env has %d entries and agentd takes %d. Nothing was run. Put them in a file that the command reads (. /tmp/env.sh)"
                        % (len(env), most))
    return env


def _fields(**kw):
    """Request fields with the unset ones dropped."""
    return {k: v for k, v in kw.items() if v is not None}


def fmt_mode(mode, typ):
    t = {"dir": "d", "symlink": "l", "chr": "c", "blk": "b", "fifo": "p", "sock": "s"}.get(typ, "-")
    bits = "".join(("rwx"[i % 3] if mode & (1 << (8 - i)) else "-") for i in range(9))
    return t + bits


def job_handle(call, n):
    return call.agent().job_handle(n)


def job_number(call, handle):
    """'j<life>-<n>' -> n. A handle from an earlier boot, or from another copy of the VM, names a job that is not in this VM, where the
    same number may be another job."""
    m = JOB_HANDLE.fullmatch(handle) if isinstance(handle, str) else None
    if not m:
        raise ToolError("job_id must look like j4f2a9c07-3 (as returned by coal_spawn)")
    if not call.agent().has_job(m.group(1), int(m.group(2))):
        raise ToolError("job %s is not in this VM: it belongs to an earlier boot or to another copy. coal_jobs lists the jobs of this one" % handle)
    return int(m.group(2))


def _limits(args):
    return _fields(mem_mb=_opt_int(args, "mem_mb", 1, 1 << 20), nproc=_opt_int(args, "nproc", 1, 1 << 16),
                   cpu_s=_opt_int(args, "cpu_s", 1, 1 << 20))


LIMIT_PROPS = {
    "mem_mb": {"type": "integer", "description": "Address-space limit in MiB for the command (RLIMIT_AS)."},
    "nproc": {"type": "integer", "description": "At most this many more processes than exist now (RLIMIT_NPROC)."},
    "cpu_s": {"type": "integer", "description": "CPU-time limit in seconds (RLIMIT_CPU)."}}
EXEC_PROPS = {
    "command": {"type": "string", "description": "Shell command line."},
    "cwd": {"type": "string", "description": "Working directory (default /)."},
    "env": {"type": "object", "additionalProperties": {"type": "string"},
            "description": "Extra environment variables, at most 512 (PAGER=cat EDITOR=true CI=1 TERM=dumb GIT_TERMINAL_PROMPT=0 are preset)."},
    **LIMIT_PROPS}


# --- lifecycle ----------------------------------------------------------------------

@tool("coal_guide", "Return the Coal OS system guide: file system layout, available commands, supported system "
      "calls, limits, what is safe or destructive and how to recover. Read it before changing anything.",
      title="Coal OS guide", read_only=True)
def coal_guide(call, a):
    return GUIDE


@tool("coal_boot", "Boot Coal OS in QEMU (headless) and wait until its in-OS agent agentd answers. "
      "Builds the OS first if no images exist (a gateway started with COAL_PREBUILT builds nothing and uses the images in "
      "its build directory). Returns once the VM is usable or fails with the kernel log tail. "
      "Disk changes persist between boots unless snapshot=true.",
      {"rebuild": {"type": "boolean", "description": "Rebuild before booting (default false)."},
       "memory_mb": {"type": "integer", "description": "Guest RAM in MiB (default: --memory / COAL_MEMORY_MB, else 512)."},
       "snapshot": {"type": "boolean", "description": "Discard disk writes on shutdown (default false)."},
       "forkable": {"type": "boolean", "description": "Keep RAM in a file and the disk as an overlay so the VM can be "
                    "snapshotted whole (coal_snapshot) and forked (coal_fork). Disk changes then do not reach the image "
                    "(default: COAL_FORKABLE)."},
       "screen": {"type": "boolean", "description": "Give the VM a screen and a keyboard, for coal_screen and coal_keys (default false: a "
                  "smaller VM that starts faster and has neither)."},
       "timeout_s": {"type": "integer", "description": "Seconds to wait for agentd (default 60)."}},
      title="Boot Coal OS", idem=True, task="always")
def coal_boot(call, a):
    return call.machine.boot(rebuild=bool(a.get("rebuild", False)),
                             memory_mb=_int(a, "memory_mb", default_memory_mb(), 16, 4096),
                             snapshot=bool(a.get("snapshot", False)), timeout=_int(a, "timeout_s", 60, 5, 600),
                             forkable=a.get("forkable"), screen=bool(a.get("screen", False)))


@tool("coal_shutdown", "Power off the VM immediately (QEMU quit; unsynced writes may be lost, run `sync` first). "
      "The disk image keeps its contents.", title="Shut down Coal OS", idem=True)
def coal_shutdown(call, a):
    return call.machine.shutdown()


@tool("coal_reboot", "Hard-reset the running VM (like the reset button: unsynced writes may be lost) and wait for "
      "agentd again. Disk contents are kept. Use this instead of running reboot inside Coal. Jobs do not survive.",
      {"timeout_s": {"type": "integer", "description": "Seconds to wait (default 60)."}},
      title="Reboot Coal OS", task="always")
def coal_reboot(call, a):
    return call.machine.reboot(_int(a, "timeout_s", 60, 5, 600))


@tool("coal_build", "Configure and build Coal OS with CMake. Returns warning/error counts and the diagnostics. "
      "An existing disk.img is not rebuilt (use coal_reset for a fresh image); clean=true deletes the whole "
      "build directory including snapshots.",
      {"clean": {"type": "boolean", "description": "Delete the build directory first."},
       "target": {"type": "string", "description": "CMake target (default: all)."}},
      title="Build Coal OS", idem=True, task="always")
def coal_build(call, a):
    ok, text = call.machine.build(clean=bool(a.get("clean", False)), target=a.get("target"))
    s = summarize_build(text)
    if not ok:
        raise ToolError("build FAILED\n" + s)
    return "build OK\n" + s


@tool("coal_snapshot", "Save the VM under a name. A forkable VM (coal_boot forkable=true) is saved whole: memory, CPU and "
      "device state and disk, and goes on running; coal_restore brings it back exactly as it was, processes included. "
      "Any other VM saves its disk image only (runs sync first). Snapshots live in <build-dir> and survive reboots and "
      "coal_shutdown. Overwrites a snapshot of the same name.",
      {"name": {"type": "string", "description": "1-64 characters: letters, digits, _ . -"}}, ["name"],
      title="Snapshot Coal OS", idem=True, task="always")
def coal_snapshot(call, a):
    return call.machine.vm_snapshot(_str(a, "name"))


@tool("coal_restore", "DESTRUCTIVE: replace the VM by a snapshot, discarding every change made since. A whole-VM "
      "snapshot resumes running processes and memory; a disk snapshot replaces the disk image and reboots.",
      {"name": {"type": "string", "description": "Snapshot name from coal_snapshot."}}, ["name"],
      title="Restore Coal OS snapshot", destructive=True, idem=True, task="always")
def coal_restore(call, a):
    return call.machine.vm_restore(_str(a, "name"))


@tool("coal_record_run", "Run a shell command in a FRESH Coal OS guest under record/replay and keep a replay bundle: the "
      "command, its inputs, the recording and the result. The guest boots from the pristine image (not this VM's disk); "
      "the command cannot reach the network or the host while it runs. coal_replay on the bundle runs it again and "
      "checks the output, exit code and guest instruction count are identical. Returns the output, exit code, guest "
      "time and the bundle path.",
      {"command": {"type": "string", "description": "Shell text, run as a script by /bin/sh."},
       "files": {"type": "object", "description": "Guest path -> text content, written into the image first.",
                 "additionalProperties": {"type": "string"}},
       "timeout_s": {"type": "integer", "description": "Guest time limit (default 120)."}}, ["command"],
      title="Record a command", task="always")
def coal_record_run(call, a):
    files = {p: str(c).encode() for p, c in (a.get("files") or {}).items()}
    m = recorder.record_run(call.machine.build_dir, _str(a, "command"), files, budget_s=_int(a, "timeout_s", 120, 5, 3600))
    r = m["result"]
    text = "exit code: %d (guest time %.3fs, %d instructions)\nbundle: %s\n--- output ---\n%s" % (
        r["exit_code"], r["guest_ns"] / 1e9, r["guest_insn"], m["dir"], r["output"])
    return text, {"bundle": m["dir"], "exit_code": r["exit_code"], "guest_ns": r["guest_ns"], "guest_insn": r["guest_insn"],
                  "output": r["output"]}


@tool("coal_replay", "Replay a bundle made by coal_record_run (QEMU replays the recording; nothing is run for real) and "
      "compare: serial output byte for byte, exit code, guest time and what the manifest says. Needs the same kernel and disk image as the "
      "recording.",
      {"bundle": {"type": "string", "description": "Bundle directory returned by coal_record_run."}}, ["bundle"],
      title="Replay a bundle", read_only=True, task="always")
def coal_replay(call, a):
    r = recorder.replay(call.machine.build_dir, _str(a, "bundle"))
    if "output" not in r:                              # a session bundle
        return _session_replay_text(r)
    if r["identical"]:
        text = "replay identical: %d instructions, output %d bytes\n%s--- output ---\n%s" % (r["guest_insn"], len(r["output"]), _not_checked(r), r["output"])
    else:
        text = "REPLAY DIFFERS\n" + "\n".join(r["differences"]) + "\n--- replayed output ---\n" + r["output"]
    return text, {"identical": r["identical"], "differences": r["differences"], "guest_ns": r["guest_ns"], "guest_insn": r["guest_insn"],
                  "not_checked": r["not_checked"]}


def _not_checked(r):
    return "(fields of the manifest that a replay cannot check: %s)\n" % ", ".join(r["not_checked"]) if r.get("not_checked") else ""


def _session_replay_text(r):
    lines = ["session replay %s: %d steps, last step ended at instruction %s" % (
        "identical" if r["identical"] else "DIFFERS", len(r["steps"]), r.get("guest_insn"))]
    lines += r["differences"]
    if r.get("stalls"):
        lines.append("(the replay stalled and was restarted %d time(s): a QEMU 8.2 idle-replay stall, see replay.md)" % r["stalls"])
    if r.get("not_checked"):
        lines.append(_not_checked(r).rstrip("\n"))
    for st in r["steps"]:
        lines.append("step %s (%s, exit %s): %s" % (st["i"], st.get("op"), st["exit_code"], st["command"]) + (" [failed: %s]" % st["error"] if st.get("error") else ""))
    return "\n".join(lines), {"identical": r["identical"], "differences": r["differences"], "guest_insn": r.get("guest_insn"),
                              "steps": r["steps"], "stalls": r.get("stalls", 0), "not_checked": r.get("not_checked", [])}


def _session(call):
    s = getattr(call.machine, "rec_session", None)
    if s is None:
        raise ToolError("no recorded session is open: call coal_session_start first")
    return s


@tool("coal_session_start", "Start a FRESH Coal OS guest under record/replay and keep it open for several steps "
      "(coal_session_run), ending in a replayable bundle (coal_session_end). Unlike coal_record_run the steps go one by one "
      "over the real agent link, so a later step can depend on an earlier one (files, state) and on what the agent saw. "
      "The guest boots from the pristine image, has no network, and is separate from this VM. One session at a time.",
      {"seed": {"type": "integer", "description": "Guest random seed (default 1)."},
       "snapshot": {"type": "string", "description": "Start a child of a fork instead: the snapshot hash coal_session_fork returned."}}, [],
      title="Start a recorded session", task="always")
def coal_session_start(call, a):
    if getattr(call.machine, "rec_session", None) is not None:
        raise ToolError("a recorded session is already open; end it with coal_session_end")
    snap = None
    if a.get("snapshot"):
        snap = getattr(call.machine, "rec_snapshots", {}).get(str(a["snapshot"]))
        if snap is None:
            raise ToolError("unknown snapshot %s: call coal_session_fork first" % a["snapshot"])
    s = recorder.Session(call.machine.build_dir, seed=_int(a, "seed", 1, 0, 1 << 30), snapshot=snap)
    s.start()
    call.machine.rec_session = s
    return "recorded session open (bundle will be %s)" % s.dir, {"bundle": s.dir}


@tool("coal_session_fork", "Fork a finished recorded session: make a snapshot of its guest as it was after a given step, to start child "
      "sessions from (coal_session_start with the returned snapshot). Each child is recorded on its own: its bundle names the "
      "parent bundle and the snapshot's sha256 and holds only its own steps, and it replays alone. QEMU cannot snapshot a "
      "recording VM, so the parent's steps are executed once more (without a log) to get the snapshot; the guest's audit "
      "lines of that run must equal the parent's or nothing is forked.",
      {"bundle": {"type": "string", "description": "Bundle directory of a finished session (coal_session_end)."},
       "after_step": {"type": "integer", "description": "Fork after this step number (default: the last step)."}}, ["bundle"],
      title="Fork a recorded session", task="always")
def coal_session_fork(call, a):
    if getattr(call.machine, "rec_session", None) is not None:
        raise ToolError("a recorded session is open; end it first")
    bundle = _str(a, "bundle")
    snap = recorder.fork_session(call.machine.build_dir, bundle, after_step=_opt_int(a, "after_step", 0, 100000))
    call.machine.rec_snapshots = getattr(call.machine, "rec_snapshots", {})
    call.machine.rec_snapshots[snap["sha256"]] = snap
    return ("forked %s after step %d: snapshot %s\nstart a child with coal_session_start snapshot=%s"
            % (os.path.basename(bundle.rstrip("/")), snap["after_step"], snap["sha256"], snap["sha256"]), {"snapshot": snap["sha256"], "after_step": snap["after_step"]})


@tool("coal_context_mount", "Mount a directory of the host (inside the gateway's allowlisted context roots, COAL_CONTEXT_ROOTS) in the guest as "
      "/ctx/<name>: the tree is there at once, with sizes and modes, and a file's data is fetched from the host when something "
      "opens it, verified in the guest against a manifest whose root hash is recorded in the session bundle. Read-only on the host: "
      "guest changes stay in the guest. Secrets (.env, keys, .ssh, credentials ...) are never shared. Works in the open recorded "
      "session (replayable without the host) or in the running VM.",
      {"path": {"type": "string", "description": "Host directory to share."},
       "name": {"type": "string", "description": "Mount name: the guest path is /ctx/<name>."},
       "allow": {"type": "array", "items": {"type": "string"}, "description": "Ordinary patterns to re-admit (e.g. .env.example); key material is never re-admitted."},
       "exclude": {"type": "array", "items": {"type": "string"}, "description": "Extra patterns to leave out (e.g. node_modules)."}},
      ["path", "name"], title="Mount a host directory in the guest", task="always")
def coal_context_mount(call, a):
    from . import context
    kw = dict(allow=list(a.get("allow") or []), exclude=list(a.get("exclude") or []))
    s = getattr(call.machine, "rec_session", None)
    if s is not None:
        info = s.mount_context(_str(a, "path"), _str(a, "name"), **kw)
    else:
        m = call.machine
        if m.ctx is None or m.ctx.client is not call.agent():
            m.ctx = context.ContextMounts(call.agent())
        info = m.ctx.mount(_str(a, "path"), _str(a, "name"), **kw)
    sk = ", ".join("%s: %d" % kv for kv in info["skipped"].items())
    return ("mounted %s at %s: %d entries, %d files, %d bytes; %d secret paths withheld%s\nroot %s (fetched lazily on open)"
            % (a["path"], info["guest_path"], info["entries"], info["files"], info["bytes"], info["denied"], "; skipped " + sk if sk else "", info["root_id"]), info)


@tool("coal_context_status", "What the guest has fetched of a context mount so far (file paths, bytes) and the mount's root hash.",
      {"name": {"type": "string", "description": "Mount name."}}, ["name"], title="Context mount status", read_only=True, task="always")
def coal_context_status(call, a):
    s = getattr(call.machine, "rec_session", None)
    st = (s.context_status if s is not None else _ctx_for(call).status)(_str(a, "name"))
    return "%d files fetched, %d bytes of %d files (%d bytes), root %s" % (
        st.get("fetched_files", 0), st.get("fetched_bytes", 0), st.get("files", 0), st.get("bytes", 0), st.get("root_id")), st


def _ctx_for(call):
    s = getattr(call.machine, "rec_session", None)
    if s is not None:
        if s.ctx is None:
            raise ToolError("no context mount in this session")
        return s.ctx
    m = call.machine
    if m.ctx is None:
        raise ToolError("no context mount in this VM; coal_context_mount makes one")
    if m.ctx.client is not m.agent:
        raise ToolError("the context mounts ended with the VM they were made in (coal_boot, coal_restore); mount again, after coal_restore under "
                        "another name")
    return m.ctx


@tool("coal_context_diff", "What the guest changed under a context mount (/ctx/<name>), as a unified diff with its sha256 and the list of "
      "added, modified and deleted files, computed against the manifest the mount was made with. Files whose size and mtime still match "
      "the manifest are not read. Changes nothing, on the host or in the guest. Review the diff, then coal_context_apply writes it.",
      {"name": {"type": "string", "description": "Mount name."}}, ["name"], title="Diff a context mount", read_only=True, task="always")
def coal_context_diff(call, a):
    d = _ctx_for(call).diff(_str(a, "name"))
    n = len(d["changes"])
    head = "%d changed file%s; diff sha256 %s" % (n, "" if n == 1 else "s", d["diff_sha256"])
    if d["unsupported"]:
        head += "\nnot written back: " + "; ".join(d["unsupported"])
    return head + ("\n\n" + d["diff"] if n else ""), {"diff_sha256": d["diff_sha256"], "changes": d["changes"], "unsupported": d["unsupported"],
                                                       "diff": d["diff"]}      # a client may show the model this part only


@tool("coal_context_apply", "Write the reviewed changes of a context mount to the host. Requires the sha256 of the diff coal_context_diff showed "
      "(the bytes written are those of that diff, not what the guest holds now). Refuses, writing nothing, if a host file changed since it "
      "was mounted, if a new file already exists on the host, if a path is withheld as a secret or excluded, or if a path leaves the mount root "
      "or runs through a symlink, or lies inside a .git directory. New files are written 0644 unless named in executable. Each file is replaced atomically. The apply is recorded (who, when, diff hash) in the session bundle. "
      "This changes the user's files: it needs their approval.",
      {"name": {"type": "string", "description": "Mount name."},
       "expected_diff_sha256": {"type": "string", "description": "The diff_sha256 of the diff that was reviewed."},
       "paths": {"type": "array", "items": {"type": "string"}, "description": "Only these paths of the diff (default: all)."},
       "backup": {"type": "boolean", "description": "Keep each replaced or deleted host file as <name>.coal-orig (a hard link made before the change). Default true."},
       "executable": {"type": "array", "items": {"type": "string"}, "description": "Added paths that may keep the executable bit the guest gave them (default: none; new files are written 0644)."}},
      ["name", "expected_diff_sha256"], title="Apply a reviewed diff to the host", destructive=True)
def coal_context_apply(call, a):
    ctx = _ctx_for(call)
    rec = ctx.apply(_str(a, "name"), _str(a, "expected_diff_sha256"), paths=list(a.get("paths") or []) or None, who=call.who,
                    backup=a.get("backup", True) is not False, executable=list(a.get("executable") or []))
    return "applied %d file%s to the host: %s" % (len(rec["applied"]), "" if len(rec["applied"]) == 1 else "s",
                                                  ", ".join("%s %s" % (x["status"], x["path"]) for x in rec["applied"])), rec


@tool("coal_session_run", "Run one shell command as the next step of the open recorded session. Returns the exit code, "
      "stdout and stderr (a non-zero exit code is a result, not an error).",
      {"command": {"type": "string", "description": "Shell text, run by /bin/sh -c."},
       "timeout_s": {"type": "integer", "description": "Guest time limit for this step (default 60)."}}, ["command"],
      title="Run a step in the recorded session", task="always")
def coal_session_run(call, a):
    r = _session(call).run(_str(a, "command"), _int(a, "timeout_s", 60, 1, 3600))
    text = "step %d: exit code %d\n--- stdout ---\n%s--- stderr ---\n%s" % (r["step"], r["exit_code"], r["stdout"], r["stderr"])
    return text, r


@tool("coal_session_write", "Write a file (text) in the open recorded session's guest. The upload is verified in a replay by the "
      "guest's own sha256 of what it received.",
      {"path": {"type": "string", "description": "Guest path."}, "content": {"type": "string", "description": "Text content."},
       "mode": {"type": "integer", "description": "Octal mode as a number, e.g. 420 for 0644 (default 0644)."}}, ["path", "content"],
      title="Write a file in the recorded session", task="always")
def coal_session_write(call, a):
    r = _session(call).write_file(_str(a, "path"), str(a.get("content", "")).encode(), mode=_int(a, "mode", 0o644, 0, 0o7777))
    return "step %d: wrote %d bytes to %s" % (r["step"], r["bytes"], a["path"]), r


@tool("coal_session_spawn", "Start a background job in the open recorded session; its exit code is audited by the guest. "
      "Returns the job number.",
      {"command": {"type": "string", "description": "Shell text, run by /bin/sh -c."}}, ["command"],
      title="Start a job in the recorded session", task="always")
def coal_session_spawn(call, a):
    r = _session(call).spawn(_str(a, "command"))
    return "step %d: job %d started" % (r["step"], r["job_id"]), r


@tool("coal_session_signal", "Send a signal (default 15) to a background job of the open recorded session.",
      {"job": {"type": "integer", "description": "Job number from coal_session_spawn."},
       "sig": {"type": "integer", "description": "Signal number (default 15)."}}, ["job"],
      title="Signal a job in the recorded session", task="always")
def coal_session_signal(call, a):
    r = _session(call).signal(_int(a, "job", 0, 1, 1 << 30), _int(a, "sig", 15, 1, 64))
    return "step %d: signalled" % r["step"], r


@tool("coal_session_wait", "Wait for a background job of the open recorded session to end and return its state.",
      {"job": {"type": "integer", "description": "Job number."}, "timeout_s": {"type": "integer", "description": "Default 60."}}, ["job"],
      title="Wait for a job in the recorded session", task="always")
def coal_session_wait(call, a):
    r = _session(call).wait_job(_int(a, "job", 0, 1, 1 << 30), _int(a, "timeout_s", 60, 1, 600))
    return "job %s: %s" % (a["job"], json.dumps({k: v for k, v in r.items() if k in ("state", "exit_code", "signal")})), r


@tool("coal_session_end", "Close the recorded session and keep the bundle. The recording is replayed once on the spot and "
      "compared with what the guest reported for every step; the call fails and keeps the bundle for inspection if it does "
      "not replay identically.",
      {}, [], title="End the recorded session", task="always")
def coal_session_end(call, a):
    s = _session(call)
    call.machine.rec_session = None
    m = s.end()
    last = m["steps"][-1].get("end_insn") if m["steps"] else 0
    return ("session recorded and replayed identically: %d steps, %d instructions\nbundle: %s" % (len(m["steps"]), last or 0, m["dir"]),
            {"bundle": m["dir"], "steps": len(m["steps"]), "guest_insn": last})


@tool("coal_session_replay", "Replay a session bundle with no host (QEMU replays the recording; nothing is run for real) and "
      "compare the console byte for byte and every step of the manifest (command, order, exit code, output, guest instruction "
      "count) with it; an edited manifest differs, and the field is named. Needs the same kernel and disk image, and the same guest options (rr tick) as the recording.",
      {"bundle": {"type": "string", "description": "Bundle directory returned by coal_session_end."}}, ["bundle"],
      title="Replay a session bundle", read_only=True, task="always")
def coal_session_replay(call, a):
    return _session_replay_text(recorder.replay_session(call.machine.build_dir, _str(a, "bundle")))


# --- verdicts (docs/agent-vm/verdict.md) ----------------------------------------------------------------------------

_TREE = "Host directory inside the gateway's context roots (COAL_CONTEXT_ROOTS), or DIR@REVISION of a git repository. Files that git ignores, files that look like secrets (even tracked ones) and submodules are left out; the answer names them."
_CASE = {"command": {"type": "string", "description": "Shell text, run in the root of the tree, e.g. python3 -m pytest -q."},
         "image": {"type": "string", "enum": ["python", "base"], "description": "python (default): Python 3.12 and pytest; base: Coal's own shell and tools."},
         "seed": {"type": "integer", "description": "Seed of the guest's random numbers (default 1)."},
         "clock": {"type": "string", "description": "The guest's clock at power-on, UTC (default 2026-01-01T00:00:00)."},
         "env": {"type": "object", "additionalProperties": {"type": "string"}, "description": "Environment variables."},
         "memory_mb": {"type": "integer", "description": "Guest memory for programs (default 256)."},
         "timeout_s": {"type": "integer", "description": "Guest seconds, of 15.6 million instructions each (default 600)."}}


def _variables(a):
    """The environment of a verdict: not for agentd, so its limits do not count. Case.check() looks at the names and values."""
    env = a.get("env") or {}
    if not isinstance(env, dict):
        raise ToolError("env must be an object of string values")
    return env


def _case(a):
    from . import verdict                               # imported when called: an ordinary VM session does without it
    return verdict.Case(_str(a, "command"), a.get("seed", 1), a.get("clock") or verdict.CLOCK, _variables(a), a.get("memory_mb", 256),
                        a.get("timeout_s", 600)).check()


def _tree(a, key):
    from . import trees
    return trees.read(_str(a, key), context.roots_from_env())


def _paths(a, key):
    v = a.get(key) or []
    if not isinstance(v, list) or not all(isinstance(p, str) for p in v):
        raise ToolError("%s must be a list of paths" % key)
    return v


@tool("coal_verdict", "Run a test command on a host source tree in a FRESH guest and get a verdict that can be computed again: the same tree, command, "
      "image, seed and clock gave the same output, bit for bit, in every check so far (one host, one QEMU version), with no recording and without KVM. Returns the exit code, the output and a small JSON "
      "receipt (about 2 KB) that `tools/coal verify` or coal_verify checks from the checker's own files and a build of the same sources. With base_tree the receipt says "
      "both verdicts (fails on the old tree, passes on the new one). The guest has no network and none of this VM's state.",
      dict({"tree": {"type": "string", "description": _TREE},
            "base_tree": {"type": "string", "description": "An older tree to run the command on first."},
            "overlay": {"type": "array", "items": {"type": "string"}, "description": "Paths taken from tree in the base_tree run: a new test on the old code."}},
           **_CASE), ["tree", "command"], title="A repeatable test verdict", task="always")
def coal_verdict(call, a):
    from . import verdict, verdict_text
    case, tree, overlay = _case(a), _tree(a, "tree"), _paths(a, "overlay")
    verdict.out_of_the_trees(verdict.receipt_dir(), [a["tree"]])
    if overlay and not a.get("base_tree"):
        raise ToolError("overlay needs base_tree")
    guest, sides = verdict.coal_guest(call.machine.build_dir, a.get("image") or "python"), [("tree", tree)]
    if a.get("base_tree"):
        base = _tree(a, "base_tree")
        overlay = verdict.used_overlay(base, tree, overlay)
        sides.insert(0, ("base_tree", verdict.with_overlay(base, tree, overlay)))
    runs = [(name, side, verdict.run(guest, side, case)) for name, side in sides]
    receipt = verdict.make_receipt(guest, case, [(side, o) for _, side, o in runs], overlay)
    path = verdict.save(receipt)
    return "%s\nreceipt: %s" % (verdict_text.verdict(case, [(n, o) for n, _, o in runs], sides), path), {
        "exit_code": runs[-1][2].exit_code, "base_exit_code": runs[0][2].exit_code if len(runs) > 1 else None, "receipt": receipt, "receipt_path": path,
        "left_out": {name: side.left_out for name, side in sides if side.left_out}}


@tool("coal_verify", "Check a receipt of coal_verdict from your own files: the guest is built from the tree you name and the command runs again. "
      "Says same, or names every field that differs. The author's QEMU, e2fsprogs and build tools cannot be confirmed; where yours are others, the answer says so. "
      "Needs a build of the same sources. Read the command it prints: a receipt for `true` is same too.",
      {"receipt": {"type": "object", "description": "The receipt's JSON."}, "tree": {"type": "string", "description": _TREE},
       "base_tree": {"type": "string", "description": "The older tree, for a receipt with two verdicts."}}, ["receipt", "tree"],
      title="Check a verdict receipt", read_only=True, task="always")
def coal_verify(call, a):
    from . import verdict, verdict_text
    receipt = verdict.check_form(a.get("receipt"))
    sides = [(key, _tree(a, key)) for key in ("base_tree", "tree") if key == "tree" or a.get(key)]
    r = verdict.verify(receipt, verdict.coal_guest(call.machine.build_dir, receipt["guest"]["image"]), sides[-1][1], sides[0][1] if len(sides) > 1 else None)
    return verdict_text.verified(r, sides), dict({k: r[k] for k in ("same", "differences", "unchecked", "notes")},
                                                 left_out={name: tree.left_out for name, tree in sides if tree.left_out})


@tool("coal_why_flipped", "Find what makes a test fail. With tree_pass: a minimal set of changed files, then changed blocks of lines in them, that makes the "
      "passing side fail in the same way: same exit status, failed tests and error messages (delta debugging; every run is repeatable, so there are no reruns for noise). "
      "It is not always THE cause: the answer says what was compared, shows the output of both failures, and starts with UNCERTAIN when something speaks against it. fails_with and passes_with "
      "give the sides different seeds, clocks or variables too. Without tree_pass and passes_with: tries other seeds, start times and variables on "
      "tree_fail and says which one matters (a flaky test). A cause that does not hold under other seeds is reported as chance. Does NOT "
      "search thread orders, and there is no network. Returns the set as a diff, the number of runs and a receipt for each side.",
      dict({"tree_fail": {"type": "string", "description": _TREE},
            "tree_pass": {"type": "string", "description": "The tree on which the command passes (default: tree_fail)."},
            "fails_with": {"type": "object", "description": "seed, clock, env of the failing side where they differ from the arguments."},
            "passes_with": {"type": "object", "description": "The same for the passing side."},
            "try_seeds": {"type": "array", "items": {"type": "integer"}, "description": "Seeds to try (default 1 to 10)."},
            "try_clocks": {"type": "array", "items": {"type": "string"}, "description": "Start times to try (default: late evening, month and year ends, a leap day)."},
            "try_env": {"type": "object", "description": "Variable name -> list of values to try."},
            "max_runs": {"type": "integer", "description": "Most guest runs (default 100, max 500)."}}, **_CASE),
      ["tree_fail", "command"], title="What flips a verdict", task="always")
def coal_why_flipped(call, a):
    from . import cause, verdict, verdict_text
    case, runs = _case(a), _int(a, "max_runs", cause.MAX_RUNS, 2, 500)
    seeds, clocks = (default if a.get(key) is None else a[key] for key, default in (("try_seeds", tuple(range(1, 11))), ("try_clocks", cause.CLOCKS)))
    cause.check_values(seeds, clocks)
    failing = _tree(a, "tree_fail")
    verdict.out_of_the_trees(verdict.receipt_dir(), [a["tree_fail"]])
    guest = verdict.coal_guest(call.machine.build_dir, a.get("image") or "python")
    if a.get("tree_pass") or a.get("passes_with") or a.get("fails_with"):
        sides = [cause.Side(tree, _changed(case, a, key)) for tree, key in (
            (failing, "fails_with"), (_tree(a, "tree_pass") if a.get("tree_pass") else failing, "passes_with"))]
        r = cause.why_flipped(guest, sides[0], sides[1], runs, cancelled=call.cancel.is_set)
        text, pairs = verdict_text.flipped(r), list(zip(sides, (r["failing"], r["passing"])))
        data = {k: r[k] for k in ("changes", "doubts", "wording", "compared", "minimal", "undo_passes", "holds", "of_seeds", "other_failures", "runs")}
        data["left_out"] = {name: side.tree.left_out for name, side in zip(("failing", "passing"), sides) if side.tree.left_out}
    else:
        env = a.get("try_env") or {}
        if not isinstance(env, dict) or not all(isinstance(v, list) and all(isinstance(x, str) for x in v) for v in env.values()):
            raise ToolError("try_env must map names to lists of strings")
        r = cause.probe(guest, failing, case, tuple(seeds), tuple(clocks), env, runs,
                        cancelled=call.cancel.is_set)
        text, pairs = verdict_text.probed(r), list(zip(r["pair"], r["outcomes"])) if r["pair"] else []
        data = {"axes": r["axes"], "complete": r["complete"], "runs": r["runs"]}
    paths = {}
    for name, (side, outcome) in zip(("failing", "passing"), pairs):
        paths[name] = verdict.save(verdict.make_receipt(guest, side.case, [(side.tree, outcome)]))
        text += "\nreceipt of the %s side: %s" % (name, paths[name])
    text = "\n".join([verdict_text.clean(line) for line in verdict_text.left_out(
        [("tree_fail", failing)] + ([("tree_pass", sides[1].tree)] if a.get("tree_pass") else []))] + [text])
    return text, dict(data, receipts=paths)


def _changed(case, a, key):
    """The case of one side: the common one with the fields of a[key]; its env is added to the common one."""
    from dataclasses import replace
    d = a.get(key) or {}
    if not isinstance(d, dict) or set(d) - {"seed", "clock", "env"}:
        raise ToolError("%s takes seed, clock and env" % key)
    try:
        return replace(case, **dict({k: d[k] for k in ("seed", "clock") if k in d}, env=dict(case.env, **_variables(d)))).check()
    except ToolError as e:
        raise ToolError("%s: %s" % (key, e))


@tool("coal_fork", "Start n copies of the VM (1 to 64) as it is now. Each child is the VM exactly as it was, with its "
      "own disk changes and fresh random numbers; memory is shared copy-on-write. Children are addressed with "
      "workspace_id (returned here); the parent keeps running (or stays paused with pause_parent) until "
      "coal_branch_commit (one child replaces it, the others and the parent are discarded) or coal_branch_abort (all "
      "children are discarded). A child can be forked again: pass its workspace_id.",
      {"n": {"type": "integer", "description": "Number of children (default 2)."},
       "pause_parent": {"type": "boolean", "description": "Keep the parent paused until the branch ends (slightly faster; "
                        "default false: the parent runs on)."}}, [],
      title="Fork Coal OS", task="always")
def coal_fork(call, a):
    n = _int(a, "n", 2, 1, 64)
    t = call.machine.fork(n, bool(a.get("pause_parent", False)))
    ids = list(call.machine.children)
    ready = ", ".join("%.2f" % x for x in t["child_ready_s"])
    text = "forked %d children in %.2fs (pause + state %.2fs; per child to agentd-ready: %s s)\n%s" % (
        n, t["total_s"], t["freeze_s"], ready, "\n".join("workspace_id: " + w for w in ids))
    return text, {"children": ids, "timing": t}


@tool("coal_branch_commit", "End a fork: the named child becomes the VM; the parent and the other children are discarded.",
      {"child": {"type": "string", "description": "workspace_id of the child to keep."}}, ["child"],
      title="Commit a forked VM", destructive=True)
def coal_branch_commit(call, a):
    return call.machine.branch_commit(_str(a, "child"))


@tool("coal_branch_abort", "End a fork: every child is discarded and the paused parent runs again.",
      title="Abort a fork", destructive=True, idem=True)
def coal_branch_abort(call, a):
    return call.machine.branch_abort()


@tool("coal_reset", "DESTRUCTIVE: throw away the disk image, rebuild the pristine one from the sources and reboot. "
      "Recovers from any mistake, including a broken /sbin/init; all files you created are lost.",
      title="Reset Coal OS to pristine", destructive=True, idem=True, task="always")
def coal_reset(call, a):
    return call.machine.restore(None)


@tool("coal_status", "Report whether the VM is running, the workspace_id, which build directory is used, which QEMU machine it is (pc or "
      "microvm) and which link carries the agent protocol (virtio serial port, COM2 or vsock).",
      title="Coal OS status", read_only=True)
def coal_status(call, a):
    m = call.machine
    up = "attached" if m.attached else ("running (pid %d)" % m.proc.pid if m.running() else "stopped")
    data = {"state": up, "workspace_id": m.workspace_id, "run_id": call.run_id, "build_dir": m.build_dir,
            "forkable": m.forkable, "generation": m.generation, "children": list(m.children)}
    extra = "\nforkable: %s, generation %d%s" % (m.forkable, m.generation, ", children: " + ", ".join(m.children) if m.children else "")
    if m.link_name and (m.attached or m.running()):
        data["link"] = m.link_name
        extra = "\nlink: %s%s" % (m.link_name, extra)
    if m.running():
        data["machine"] = m.machine_type
        extra = "\nmachine: %s%s" % (m.machine_type, extra)
    return "Coal: %s\nworkspace_id: %s\nrun_id: %s\nbuild dir: %s%s" % (up, m.workspace_id, call.run_id, m.build_dir, extra), data


# --- commands -------------------------------------------------------------------------

def _stream_note(name, s):
    if not s.get("truncated"):
        return None
    where = " in the VM at %s" % s["path"] if s.get("path") else " (not kept: over the spill limit)"
    return "%s: %d of %d bytes shown; the full output is%s. Read the rest with coal_read_file offset/max_bytes." % (
        name, s["bytes_returned"], s["bytes_total"], where)


def format_exec(r, timeout_ms):
    """The text a client reads for a finished command: status line, then each stream."""
    out = "exit code: %d" % r["exit_code"]
    if r.get("timed_out"):
        out += " (timed out after %d ms, killed)" % timeout_ms
    elif r.get("killed_by") == "cancel":
        out += " (cancelled)"
    elif r.get("killed_by"):
        out += " (killed: %s)" % r["killed_by"]
    elif r.get("signal"):
        out += " (signal %d)" % r["signal"]
    if r["stdout"].get("truncated") or r["stderr"].get("truncated"):
        out += " (output truncated)"
    for name in ("stdout", "stderr"):
        if r[name]["text"]:
            out += "\n--- %s ---\n%s" % (name, r[name]["text"])
    if r.get("placeholder"):
        out += "\n" + r["placeholder"]
    notes = [n for n in (_stream_note("stdout", r["stdout"]), _stream_note("stderr", r["stderr"])) if n]
    notes += ["rlimit hit: %s" % ", ".join(r["rlimit_hits"])] if r.get("rlimit_hits") else []
    return out + ("\n" + "\n".join(notes) if notes else "")


@tool("coal_run", "Run a shell command inside Coal OS (/bin/sh -c) and return exit code, stdout and stderr, "
      "plus structured content: exit_code, signal, duration_ms, timed_out, killed_by, cwd and per stream "
      "bytes_total, bytes_returned, truncated and the path of the full output. Runs as root with full access; "
      "changes persist on the disk image. rm, mv, redirections (>), mount and writes to /sbin/init, "
      "/sbin/agentd or /bin/sh are destructive; poweroff/halt/reboot end the session. The command is "
      "non-interactive (stdin is /dev/null, no terminal). Output keeps the first head_bytes (2000) and the last "
      "tail_bytes (6000) of each stream; the full text is saved in the VM. After timeout_ms (default 120000) the "
      "command and its whole process group are killed. Use coal_spawn for long commands.",
      {**EXEC_PROPS,
       "timeout_ms": {"type": "integer", "description": "Kill after this many ms (default 120000, max 600000)."},
       "head_bytes": {"type": "integer", "description": "Bytes kept from the start of each stream (default 2000)."},
       "tail_bytes": {"type": "integer", "description": "Bytes kept from the end of each stream (default 6000)."}},
      ["command"], title="Run command in Coal OS",
      task=lambda a: isinstance(a.get("timeout_ms"), (int, float)) and a["timeout_ms"] > LONG_RUN_MS)
def coal_run(call, a):
    t = _int(a, "timeout_ms", 120000, 100, 600000)
    fields = _fields(cmd=_str(a, "command"), cwd=_str(a, "cwd", False), env=_env(call, a), timeout_ms=t,
                     head=_opt_int(a, "head_bytes", 0, 1 << 20), tail=_opt_int(a, "tail_bytes", 0, 1 << 20),
                     **_limits(a))
    r = call.agent().request("exec", timeout=t / 1000 + 10, cancel=call.cancel, **fields)
    data = {k: r[k] for k in ("exit_code", "signal", "duration_ms", "timed_out", "killed_by", "cwd",
                              "rlimit_hits", "stdout", "stderr") if k in r}
    if r.get("placeholder"):
        data["placeholder"] = r["placeholder"]
    return format_exec(r, t), data


@tool("coal_spawn", "Start a shell command in the background and return a job handle at once. The job has its own "
      "process group and its output goes to files in the VM; follow it with coal_job_status and coal_job_output. "
      "Jobs end when the VM reboots.",
      {**EXEC_PROPS,
       "timeout_ms": {"type": "integer", "description": "Kill the job after this many ms (default: never)."}},
      ["command"], title="Start a background job")
def coal_spawn(call, a):
    r = call.agent().request("spawn", **_fields(cmd=_str(a, "command"), cwd=_str(a, "cwd", False), env=_env(call, a),
                                                timeout_ms=_opt_int(a, "timeout_ms", 1, 24 * 3600000),
                                                **_limits(a)))
    h = job_handle(call, r["job_id"])
    data = {"job_id": h, "pid": r["pid"], "stdout_path": r["stdout_path"], "stderr_path": r["stderr_path"]}
    return "started job %s (pid %d); output in %s and %s" % (h, r["pid"], r["stdout_path"], r["stderr_path"]), data


@tool("coal_jobs", "List the background jobs of this boot: handle, state, age and command.",
      title="List background jobs", read_only=True)
def coal_jobs(call, a):
    jobs = [j for j in call.agent().request("job.list")["jobs"] if not j.get("exec")]
    for j in jobs:
        j["job_id"] = job_handle(call, j["job_id"])
    rows = ["%-13s %-8s %8d ms  %s" % (j["job_id"], j["state"], j["age_ms"], j["cmd"]) for j in jobs]
    return "%d job(s)\n%s" % (len(jobs), "\n".join(rows)), {"jobs": jobs}


@tool("coal_job_status", "State of a background job: running or exited, exit code, signal, duration, killed_by "
      "(timeout, cancel, signal, rlimit_cpu) and any resource limit it hit. With wait_ms it blocks until the "
      "job ends or the time is up. release=true frees the job and deletes its output files once it has exited.",
      {"job_id": {"type": "string", "description": "Handle from coal_spawn, like j4f2a9c07-3."},
       "wait_ms": {"type": "integer", "description": "Wait up to this long for the job to end (default 0, max 600000)."},
       "release": {"type": "boolean", "description": "Forget the job after reporting it (only if it has exited)."}},
      ["job_id"], title="Background job status")
def coal_job_status(call, a):
    handle, n = _str(a, "job_id"), job_number(call, _str(a, "job_id"))
    wait = _int(a, "wait_ms", 0, 0, 600000)
    agent = call.agent()
    r = agent.request("job.wait" if wait else "job.poll", timeout=wait / 1000 + 10, job_id=n,
                      **({"timeout_ms": wait} if wait else {}), cancel=call.cancel if wait else None)
    data = {k: r[k] for k in ("pid", "state", "exit_code", "signal", "duration_ms", "timed_out", "killed_by",
                              "cwd", "rlimit_hits", "stdout_path", "stderr_path", "cmd") if k in r}
    data["job_id"] = handle
    text = "job %s: %s" % (handle, r["state"])
    if r["state"] == "exited":
        text += ", exit code %d" % r["exit_code"]
        if r.get("signal"):
            text += ", signal %d" % r["signal"]
        if r.get("killed_by"):
            text += ", killed by %s" % r["killed_by"]
    text += " after %d ms" % r["duration_ms"]
    if r.get("rlimit_hits"):
        text += "\nrlimit hit: %s" % ", ".join(r["rlimit_hits"])
    if a.get("release"):
        agent.request("job.release", job_id=n)
        text += "\nreleased"
    return text, data


@tool("coal_job_output", "Read the output of a background job from a byte offset; pass next_offset back to "
      "read on (tail -f style). stream is stdout or stderr.",
      {"job_id": {"type": "string", "description": "Handle from coal_spawn."},
       "stream": {"type": "string", "enum": ["stdout", "stderr"], "description": "Default stdout."},
       "offset": {"type": "integer", "description": "Byte offset to start at (default 0)."},
       "max_bytes": {"type": "integer", "description": "At most this many bytes (default 32768)."}},
      ["job_id"], title="Background job output", read_only=True)
def coal_job_output(call, a):
    r = call.agent().request("job.tail", job_id=job_number(call, _str(a, "job_id")),
                             stream=a.get("stream", "stdout"), offset=_int(a, "offset", 0, 0, (1 << 31) - 1),
                             limit=_int(a, "max_bytes", 32768, 1, 90000))
    data = {k: r[k] for k in ("offset", "len", "next_offset", "size", "eof", "text")}
    return "%s: %d bytes from offset %d, next_offset %d%s\n%s" % (
        a.get("stream", "stdout"), r["len"], r["offset"], r["next_offset"],
        " (end of output)" if r["eof"] else "", r["text"]), data


@tool("coal_job_signal", "Send a signal to a running background job's whole process group (default SIGTERM).",
      {"job_id": {"type": "string", "description": "Handle from coal_spawn."},
       "signal": {"type": "integer", "description": "Signal number 1-31 (default 15; 9 kills)."}},
      ["job_id"], title="Signal a background job", destructive=True)
def coal_job_signal(call, a):
    sig = _int(a, "signal", 15, 1, 31)
    call.agent().request("job.signal", job_id=job_number(call, _str(a, "job_id")), sig=sig)
    return "sent signal %d to job %s" % (sig, a["job_id"])


# --- files ----------------------------------------------------------------------------

def _in_flight(agent, requests, window, timeout=15.0):
    """Sends the (op, fields) requests in order, at most `window` of them unanswered, and yields their results in order.

    agentd runs requests in the order sent, so the guest works on a chunk while the host encodes and sends the next. A
    failure (or the consumer stopping early) leaves the later requests to answer into nothing.
    """
    if window <= 1:                         # one at a time needs nothing but request()
        for op, fields in requests:
            yield agent.request(op, timeout=timeout, **fields)
        return
    sent = collections.deque()
    try:
        for op, fields in requests:
            sent.append(agent.send(op, **fields))
            if len(sent) >= window:
                yield agent.result(sent.popleft(), timeout)
        while sent:
            yield agent.result(sent.popleft(), timeout)
    finally:
        agent.forget(sent)


def _read_chunks(agent, path, offset, limit):
    """Yields (raw bytes, file size) pieces of path from offset, at most limit bytes (None: to the end)."""
    chunk = agent.hello.get("fs_chunk", READ_CHUNK)
    end = None if limit is None else offset + limit
    form = read_fields(agent)

    def piece_of(r, at):
        piece = data_of(r)
        if len(piece) != r["len"] or r.get("offset", at) != at:
            raise ToolError("fs.read: agentd sent %d bytes of offset %s but announced %d, asked at offset %d (link error)"
                            % (len(piece), r.get("offset"), r["len"], at))
        return piece

    # the first chunk alone: most files end in it, and its reply says how much there is to ask for
    first = agent.request("fs.read", path=path, offset=offset, limit=chunk if end is None else min(chunk, end - offset), **form)
    piece = piece_of(first, offset)
    if not piece:
        return
    yield piece, first["size"]
    pos = offset + len(piece)
    stop = first["size"] if end is None else min(end, first["size"])
    if first.get("eof") or pos >= stop:
        return
    starts = range(pos, stop, chunk)
    window = WINDOW if getattr(agent, "read_ahead", False) else 1    # replies queue up on the link: only where it holds them back
    replies = _in_flight(agent, (("fs.read", dict(path=path, offset=at, limit=min(chunk, stop - at), **form)) for at in starts), window)
    r = first
    for at, r in zip(starts, replies):
        piece = piece_of(r, at)
        if piece:
            yield piece, r["size"]
        if len(piece) < min(chunk, stop - at):          # the file shrank under the read: what it holds now has been sent
            replies.close()
            return
    while not r.get("eof") and (end is None or stop < end):      # the file grew under the read: follow it chunk by chunk
        r = agent.request("fs.read", path=path, offset=stop, limit=chunk if end is None else min(chunk, end - stop), **form)
        piece = piece_of(r, stop)
        if not piece:
            return
        yield piece, r["size"]
        stop += len(piece)


@tool("coal_read_file", "Read a file from the Coal OS file system. Text is returned as is, binary as base64. With save_to the "
      "bytes are written to that path on the HOST: only inside the gateway's allowed host roots (COAL_HOST_ROOTS), never inside "
      ".git or to a path the secrets filter withholds, and an existing file only with overwrite.",
      {"path": {"type": "string", "description": "Absolute path inside Coal."},
       "offset": {"type": "integer", "description": "Start offset in bytes."},
       "max_bytes": {"type": "integer", "description": "Bytes to read (default 65536, max 4 MiB; with save_to the default is the whole file)."},
       "encoding": {"type": "string", "enum": ["utf-8", "base64"], "description": "Force base64 output."},
       "save_to": {"type": "string", "description": "Host path to write the bytes to instead of returning them. It appears when all of them have arrived."},
       "overwrite": {"type": "boolean", "description": "Let save_to replace an existing file (default false)."}},
      ["path"], title="Read file in Coal OS (save_to writes a host file)", destructive=True)
def coal_read_file(call, a):
    path, offset, save = _str(a, "path"), _int(a, "offset", 0, 0, (1 << 31) - 1), _str(a, "save_to", False)
    agent = call.agent()
    if save:
        limit = _int(a, "max_bytes", 0, 1, 1 << 31) if a.get("max_bytes") is not None else None
        total, size = 0, None
        with hostfiles.host_output(save, bool(a.get("overwrite", False))) as f:
            for piece, size in _read_chunks(agent, path, offset, limit):
                f.write(piece)
                total += len(piece)
        return "saved %d bytes to %s (file size %s)" % (total, save, size)
    data, size = b"", None
    for piece, size in _read_chunks(agent, path, offset, _int(a, "max_bytes", 65536, 1, MAX_READ)):
        data += piece
    head = "%s: %d bytes from offset %d (file size %s)" % (path, len(data), offset, size)
    if a.get("encoding") == "base64":
        return head + "\n" + base64.b64encode(data).decode()
    try:
        return head + "\n" + data.decode("utf-8")
    except UnicodeDecodeError:
        return head + " [binary; showing base64]\n" + base64.b64encode(data).decode()


def write_bytes(agent, path, data, mode=0o644, append=False):
    """Stores data in the guest in chunks; agentd renames the finished file into place (atomic).

    With append the chunks are appended in place instead, which is not atomic.
    """
    step = agent.hello.get("fs_chunk", READ_CHUNK)
    starts = range(0, max(len(data), 1), step)
    # "offset" lets agentd refuse a chunk that does not continue the upload, so chunks may go out before the replies to
    # the earlier ones are in; an agentd that does not check it (or an append, which has no such check) gets one at a time
    window = WINDOW if agent.hello.get("fs_write_offset") and not append else 1
    raw = agent.hello.get("fs_write_raw")

    def requests():
        for i in starts:
            fields = dict(path=path, mode=mode, append=append, more=i + step < len(data),
                          data=Raw(data[i:i + step]) if raw else Base64(binascii.b2a_base64(data[i:i + step], newline=False)))
            if not append:
                fields["offset"] = i
            yield "fs.write", fields

    def run():
        for i, r in zip(starts, _in_flight(agent, requests(), window, timeout=30)):
            if r.get("written") != len(data[i:i + step]):
                raise ToolError("fs.write: agentd stored %s of %d bytes at offset %d (link error); "
                                "the file is incomplete" % (r.get("written"), len(data[i:i + step]), i))

    lock = None if append else getattr(agent, "upload_lock", None)
    if lock is None:
        return run()
    with lock:                          # a second upload on this link, even of one chunk, would make agentd drop the first
        run()


def _mode(mode):
    try:
        return int(mode, 8) if isinstance(mode, str) else int(mode)
    except ValueError:
        raise ToolError("mode must be an octal string or an integer")


def _write_mode(a, agent, path):
    """(permissions, note) for the file that is about to be written at `path`: the `mode` argument, else those of the file it replaces, else
    0644. The new content does not get a setuid, setgid or sticky bit by itself, and a symbolic link is replaced, not followed: the note says so."""
    if a.get("mode") is not None:
        return _mode(a["mode"]), ""
    try:
        old = agent.request("fs.stat", path=path)
    except AgentError:                                           # most often: there is no such file yet
        return 0o644, ""
    if old.get("type") == "symlink":
        return 0o644, "; it replaces a symbolic link, whose target is unchanged"
    if old.get("type") != "file":
        return 0o644, ""
    mode = old["mode"] & 0o777
    return mode, "; its mode was %o and is now %o, give mode=\"%o\" to keep it" % (old["mode"], mode, old["mode"]) if old["mode"] != mode else ""


@tool("coal_write_file", "Write a file in the Coal OS file system. Provide exactly one of content, "
      "content_base64 or host_path (any file readable on the host). The write is atomic (temp file, then "
      "rename). host_path must lie inside the gateway's allowed host roots (COAL_HOST_ROOTS) and pass the secrets filter. Overwrites an existing file unless append is set. Overwriting /sbin/init, /sbin/agentd, "
      "/bin/sh or /bin/coalbox can make the VM unreachable (recover with coal_restore/coal_reset); take a "
      "coal_snapshot first.",
      {"path": {"type": "string", "description": "Absolute destination path inside Coal."},
       "content": {"type": "string", "description": "Text content."},
       "content_base64": {"type": "string", "description": "Binary content, base64 encoded."},
       "host_path": {"type": "string", "description": "Host file to upload."},
       "append": {"type": "boolean", "description": "Append instead of truncating."},
       "mode": {"type": ["integer", "string"], "description": "Permissions, e.g. \"755\" (octal string) or 493. Default: those of the file that is replaced without setuid, setgid and sticky, else 644."}},
      ["path"], title="Write file in Coal OS", destructive=True, idem=True)
def coal_write_file(call, a):
    path = _str(a, "path")
    sources = [k for k in ("content", "content_base64", "host_path") if a.get(k) is not None]
    if len(sources) != 1:
        raise ToolError("give exactly one of content, content_base64, host_path")
    if "content" in sources:
        data = _str(a, "content", required=False).encode()
    elif "content_base64" in sources:
        try:
            data = base64.b64decode(_str(a, "content_base64", required=False), validate=True)
        except ValueError:
            raise ToolError("content_base64 is not valid base64")
    else:
        data = hostfiles.read_host_file(_str(a, "host_path"))
    append, agent = bool(a.get("append", False)), call.agent()
    mode, note = (_mode(0o644 if a.get("mode") is None else a["mode"]), "") if append else _write_mode(a, agent, path)       # an append leaves the mode alone
    write_bytes(agent, path, data, mode, append)
    return "wrote %d bytes to %s%s" % (len(data), path, note)


@tool("coal_download", "Download a URL on the HOST (http and https) and write it into the Coal file system. "
      "Gives Coal HTTPS downloads, which Coal itself cannot do yet. Only public addresses unless the gateway runs with "
      "COAL_NET=open (then the host and its LAN too). Overwrites an existing file; the same "
      "cautions as coal_write_file apply.",
      {"url": {"type": "string", "description": "http:// or https:// URL."},
       "path": {"type": "string", "description": "Absolute destination path inside Coal."},
       "max_bytes": {"type": "integer", "description": "Abort above this size (default 16 MiB, max 256 MiB)."},
       "timeout_s": {"type": "integer", "description": "Network timeout in seconds (default 30)."},
       "mode": {"type": ["integer", "string"], "description": "Permissions, e.g. \"755\". Default: those of the file that is replaced without setuid, setgid and sticky, else 644."}},
      ["url", "path"], title="Download a URL into Coal OS", destructive=True, idem=True)
def coal_download(call, a):
    url, path = _str(a, "url"), _str(a, "path")
    limit = _int(a, "max_bytes", 16 * 1024 * 1024, 1, 256 * 1024 * 1024)
    timeout = _int(a, "timeout_s", 30, 1, 600)
    if not re.match(r"https?://", url, re.I):
        raise ToolError("url must start with http:// or https://")
    data = hostfiles.fetch(url, timeout, limit)
    mode, note = _write_mode(a, call.agent(), path)
    write_bytes(call.agent(), path, data, mode)
    return "downloaded %d bytes from %s to %s%s" % (len(data), url, path, note)


@tool("coal_ls", "List a directory in Coal OS in ls -l style (type/mode, uid, gid, size, name).",
      {"path": {"type": "string", "description": "Directory (default /)."}},
      title="List directory in Coal OS", read_only=True)
def coal_ls(call, a):
    path = a.get("path", "/")
    r = call.agent().request("fs.list", path=path)
    rows = ["%s %5d %5d %9d %s%s" % (fmt_mode(e["mode"], e["type"]), e["uid"], e["gid"], e["size"], e["name"],
                                    "/" if e["type"] == "dir" else "")
            if "type" in e else "?????????? %s" % e["name"]
            for e in sorted(r["entries"], key=lambda e: e["name"])]
    if r.get("truncated"):
        rows.append("... (listing truncated)")
    return "%s: %d entries\n%s" % (path, len(r["entries"]), "\n".join(rows)), {"entries": r["entries"]}


@tool("coal_stat", "Type, size, mode, owner and modification time of one path in Coal OS.",
      {"path": {"type": "string", "description": "Absolute path."}}, ["path"],
      title="Stat a path in Coal OS", read_only=True)
def coal_stat(call, a):
    path = _str(a, "path")
    r = call.agent().request("fs.stat", path=path)
    data = {k: r[k] for k in ("type", "size", "mode", "uid", "gid", "mtime") if k in r}
    return "%s: %s %s %d bytes uid %d gid %d mtime %d" % (
        path, r["type"], fmt_mode(r["mode"], r["type"]), r["size"], r["uid"], r["gid"], r["mtime"]), data


@tool("coal_mkdir", "Create a directory in Coal OS (parents=true also creates missing parents and accepts an existing one).",
      {"path": {"type": "string", "description": "Absolute path."},
       "parents": {"type": "boolean", "description": "Create parents as needed."},
       "mode": {"type": ["integer", "string"], "description": "Permissions, e.g. \"755\"."}},
      ["path"], title="Make a directory in Coal OS", idem=True)
def coal_mkdir(call, a):
    path = _str(a, "path")
    call.agent().request("fs.mkdir", path=path, parents=bool(a.get("parents", False)), mode=_mode(0o755 if a.get("mode") is None else a["mode"]))
    return "created " + path


@tool("coal_remove", "DESTRUCTIVE: delete a file or an empty directory in Coal OS; recursive=true deletes a whole tree.",
      {"path": {"type": "string", "description": "Absolute path."},
       "recursive": {"type": "boolean", "description": "Delete directories with their contents."}},
      ["path"], title="Remove a path in Coal OS", destructive=True, idem=True)
def coal_remove(call, a):
    path = _str(a, "path")
    call.agent().request("fs.remove", path=path, recursive=bool(a.get("recursive", False)))
    return "removed " + path


@tool("coal_ps", "List processes in Coal OS (from /proc): pid, parent, state, name.",
      title="List processes in Coal OS", read_only=True)
def coal_ps(call, a):
    procs = sorted(call.agent().request("sys.ps")["processes"], key=lambda p: p["pid"])
    rows = ["  PID  PPID STATE        NAME"] + ["%5d %5d %-12s %s" % (p["pid"], p["ppid"], p["state"], p["name"]) for p in procs]
    return "\n".join(rows), {"processes": procs}


@tool("coal_sysinfo", "Kernel identification (uname), uptime and memory info from Coal OS.",
      title="Coal OS system info", read_only=True)
def coal_sysinfo(call, a):
    r = call.agent().request("sys.info")
    head = " ".join(r.get(k, "?") for k in ("sysname", "nodename", "release", "version", "machine"))
    return "%s\n--- /proc/uptime ---\n%s\n--- /proc/meminfo ---\n%s" % (
        head, r.get("uptime", "n/a").strip(), r.get("meminfo", "n/a").strip())


# --- console ---------------------------------------------------------------------------

@tool("coal_kernel_log", "Tail of the kernel's serial console log (COM1) since boot. Use it to diagnose boot "
      "failures and panics.", {"lines": {"type": "integer", "description": "Lines to return (default 100)."}},
      title="Kernel log", read_only=True)
def coal_kernel_log(call, a):
    return call.machine.kernel_log(_int(a, "lines", 100, 1, 5000))


@tool("coal_screen", "Read the 80x25 VGA text screen of the VM as plain text (what a monitor would show). "
      "The VM has a screen only when it was booted with coal_boot screen=true.",
      title="Screen text", read_only=True)
def coal_screen(call, a):
    return call.machine.screen()


# QEMU key names for typing on the console. The console uses the Norwegian
# layout, so punctuation is mapped to the physical keys that produce it there.
_KEYS = {" ": "spc", "\n": "ret", "\t": "tab", "-": "slash", "_": "shift-slash", ".": "dot",
         ",": "comma", ":": "shift-dot", ";": "shift-comma", "/": "shift-7", "=": "shift-0",
         "!": "shift-1", '"': "shift-2", "#": "shift-3", "&": "shift-6", "(": "shift-8",
         ")": "shift-9", "?": "shift-minus", "+": "minus", "*": "shift-backslash",
         "'": "backslash", "<": "less", ">": "shift-less", "|": "grave_accent"}
NAMED_KEYS = {"up", "down", "left", "right", "ret", "esc", "spc", "tab", "backspace", "delete",
              "home", "end", "pgup", "pgdn", "ctrl-c", "ctrl-d", "ctrl-f", "ctrl-l", "ctrl-q", "ctrl-s", "ctrl-u", "ctrl-z"}


def _qemu_key(ch):
    if ch in _KEYS:
        return _KEYS[ch]
    if ch.isdigit() or ("a" <= ch <= "z"):
        return ch
    if "A" <= ch <= "Z":
        return "shift-" + ch.lower()
    raise ToolError("cannot type %r on the console; use coal_run for such input" % ch)


@tool("coal_keys", "Type on the VM's keyboard, as a person at the console would: `text` is typed key by key "
      "(letters, digits, space, newline and common punctuation), then each name in `keys` is pressed "
      "(up, down, left, right, ret, esc, tab, backspace, ctrl-c, ctrl-d, ctrl-s, ctrl-q, ...). Use it for interactive, "
      "full-screen programs on the console (the shell on the screen, games, editors) and read the result "
      "with coal_screen. Needs coal_boot screen=true. Input goes to whatever runs on the console; coal_run is better for scripted commands.",
      {"text": {"type": "string", "description": "Characters to type."},
       "keys": {"type": "array", "items": {"type": "string"}, "description": "Named keys to press after the text."},
       "delay_ms": {"type": "integer", "description": "Pause between keys (default 30)."}},
      title="Type on the console")
def coal_keys(call, a):
    text = a.get("text") or ""
    keys = a.get("keys") or []
    if not isinstance(text, str) or not isinstance(keys, list):
        raise ToolError("text must be a string and keys a list of key names")
    seq = [_qemu_key(c) for c in text]
    for k in keys:
        if k not in NAMED_KEYS:
            raise ToolError("unknown key %r; known: %s" % (k, ", ".join(sorted(NAMED_KEYS))))
        seq.append(k)
    if len(seq) > 500:
        raise ToolError("at most 500 keys per call")
    call.machine.need_console()
    delay = _int(a, "delay_ms", 30, 0, 2000) / 1000.0
    for k in seq:
        call.machine._monitor("sendkey " + k)
        if delay:
            time.sleep(delay)
    return "sent %d key(s) to the console" % len(seq)


def listing():
    return [t.listing() for t in TOOLS]
