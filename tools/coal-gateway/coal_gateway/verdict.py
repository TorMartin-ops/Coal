"""A test verdict that anyone can compute again: one command on one source tree in a fresh one-CPU guest, with nothing from the host.

    run(coal_guest(build), tree, Case("python3 -m pytest -q"))  ->  Outcome (exit code, output, guest instruction count)
    make_receipt(...)  ->  about 1 KB of JSON                    verify(receipt, ...)  ->  {"same": bool, "differences": [...]}

The tree goes into the RAM root before power-on. There is no recording, no network and no input, the clock starts at a fixed time and counts
instructions (QEMU TCG with -icount), and the random numbers come from a seed. So the same inputs give the same bits; that is QEMU's
doing, and it holds for another kernel too: a Guest is a kernel, an image and a command line (see guest_from_file).
A receipt is a claim, not a proof: verify() takes nothing from it but names, and runs the command on the checker's own files."""
import fcntl
import hashlib
import json
import os
import re
import shlex
import shutil
import struct
import subprocess
import tempfile
import time
from dataclasses import dataclass, field

from . import recorder, trees
from .errors import ToolError

FORMAT = 2
KIND = "coal-verdict"
WORK = "/tree"                          # where the tree lies in the guest
SCRIPT = "/coal-verdict.sh"
BEGIN = "@@COALVERDICT"                 # printed by SCRIPT: the command's output starts after it
CLOCK = "2026-01-01T00:00:00"
CLOCK_FORM = re.compile(r"20\d\d-(0[1-9]|1[0-2])-(0[1-9]|[12]\d|3[01])T([01]\d|2[0-3]):[0-5]\d:[0-5]\d")
ENV_NAME = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")
DUMP = re.compile(r"\n?\[ *\d+\.\d+\] \[WARN \] stall: STALL DUMP .*", re.S)       # the kernel's state, printed when the time is up
TAIL = 240                              # characters of output in a receipt
IMAGES = ("python", "base")
IMAGE_MB = {"python": 96, "base": 64}
RECIPE = 2                              # bump when the images below change
PRELUDE = "export PATH=/usr/local/bin:/usr/bin:/bin:/usr/sbin:/sbin HOME=/tmp LC_ALL=C.UTF-8 TZ=UTC TERM=dumb\n"


# --- the guest: a kernel, an image and a command line ---------------------------------------------------------------


@dataclass
class Guest:
    name: str
    image_name: str
    kernel: str
    image: str
    format: str = "ext2"                # how the tree gets into the image: ext2 (Coal's RAM root) or cpio (an initramfs, for Linux)
    append: str = ""                    # the kernel command line of a kernel that is not Coal's
    init: str = ""                      # cpio: a script that becomes /coal-init
    built_with: str = ""                # versions of the tools that made the kernel and the image, for the reader of a receipt
    _ids: dict = field(default_factory=dict)

    def ids(self):
        """What a receipt says about the machine. The files are hashed once per Guest object."""
        if not self._ids:
            qemu = recorder._qemu()
            self._ids = {"name": self.name, "image": self.image_name, "kernel_sha256": recorder.sha256_file(self.kernel),
                         "image_sha256": recorder.sha256_file(self.image), "qemu": qemu.qemu_version(),
                         "e2fsprogs": _e2fsprogs() if self.format == "ext2" else "", "built_with": self.built_with}
            if self.init:
                with open(self.init, "rb") as f:
                    self._ids["image_sha256"] = _sha(self._ids["image_sha256"].encode() + f.read())
        return dict(self._ids)


def _sha(data):
    return hashlib.sha256(data).hexdigest()


def _version(*command):
    """The first version number that a tool prints, or "?"."""
    try:
        r = subprocess.run(command, capture_output=True, text=True)
    except OSError:
        return "?"
    m = re.search(r"\d+\.[\d.]*\d", r.stdout + r.stderr)
    return m.group() if m else "?"


def _e2fsprogs():
    from testkit import ext2img
    return _version(ext2img.mkext2().tool("debugfs"), "-V")


def bare_elf(data):
    """An ELF program with only what is loaded: header, program headers and segments. Symbols and debug information, which hold the paths
    of the build directory, are gone. No tool does this, so no tool's version changes the bytes."""
    if data[:6] != b"\x7fELF\x02\x01":
        raise ToolError("the kernel is not a 64-bit ELF file")
    table, n = struct.unpack_from("<Q", data, 32)[0], struct.unpack_from("<H", data, 56)[0]
    parts = [(0, 64), (table, 56 * n)]
    for i in range(n):
        offset, _, _, size = struct.unpack_from("<4Q", data, table + 56 * i + 8)
        parts.append((offset, size))
    out = bytearray(max(at + size for at, size in parts))
    for at, size in parts:
        out[at:at + size] = data[at:at + size]
    struct.pack_into("<Q", out, 40, 0)                      # no section table
    struct.pack_into("<3H", out, 58, 64, 0, 0)
    return bytes(out)


def _bare_kernel(kernel):
    """The bare form of a kernel, kept with the images."""
    path = os.path.join(_cache(), "kernel-%s.elf" % recorder.sha256_file(kernel)[:16])
    if not os.path.exists(path):
        with open(kernel, "rb") as f:
            data = bare_elf(f.read())
        part = "%s.%d" % (path, os.getpid())
        with open(part, "wb") as f:
            f.write(data)
        os.replace(part, path)
    return path


def _cache():
    base = os.environ.get("XDG_CACHE_HOME") or os.path.join(os.path.expanduser("~"), ".cache")
    return os.path.join(base, "coal-verdict", "images")


def _build_image(disk, name, out):
    from testkit import ext2img, python_suite
    with tempfile.TemporaryDirectory(prefix="coal-image-") as extra:
        links = {"env": "/bin/coalbox"}
        if name == "python":
            shutil.copytree(python_suite._tree(), os.path.join(extra, "py"), symlinks=True, ignore=shutil.ignore_patterns("done"))
            links.update({"python3": "/py/bin/python3.12", "python": "/py/bin/python3.12"})
        os.makedirs(os.path.join(extra, "usr", "bin"))
        for link, target in links.items():
            os.symlink(target, os.path.join(extra, "usr", "bin", link))
        ext2img.rebuild(disk, out, extra, size_mib=IMAGE_MB[name])


def coal_guest(build_dir, image="python"):
    """Coal's kernel (bare_elf) with a prepared base image: the build's pristine disk, made smaller, plus Python 3.12 and pytest
    ("python"). Both are kept in ~/.cache/coal-verdict under the hash of what they are made from."""
    recorder._qemu()
    if image not in IMAGES:
        raise ToolError("unknown image %r (known: %s; for another one describe a guest in a file)" % (image, ", ".join(IMAGES)))
    from testkit import python_suite
    kernel, disk = recorder._images(build_dir)
    made_by = "mke2fs %s, strip %s" % (_e2fsprogs(), _version("strip", "--version"))
    key = _sha(json.dumps([RECIPE, image, IMAGE_MB[image], recorder.sha256_file(disk), python_suite.RECIPE, python_suite.PBS_SHA256,
                           python_suite.WHEELS, made_by]).encode())[:16]
    path = os.path.join(_cache(), "%s-%s.img" % (image, key))
    os.makedirs(_cache(), exist_ok=True)
    with open(os.path.join(_cache(), image + ".lock"), "w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if not os.path.exists(path):
            _build_image(disk, image, path + ".part")
            os.replace(path + ".part", path)
    try:
        with open(os.path.join(build_dir, "built-with.txt")) as f:
            built = f.read(200).strip()
    except OSError:                                         # a build from before this file was written
        built = "?"
    return Guest("coal", image, _bare_kernel(kernel), path, built_with="%s; image: %s" % (built, made_by))


def guest_from_file(path):
    """A guest that the user supplies: JSON with name, kernel, image, format (ext2 or cpio), append and init; paths are relative to the
    file. What such an image must do is in docs/agent-vm/verdict.md."""
    try:
        with open(path) as f:
            d = json.load(f)
        g = {k: str(d[k]) for k in ("name", "kernel", "image")}
    except (OSError, ValueError, KeyError, TypeError) as e:
        raise ToolError("not a guest description: %s (%s)" % (path, e))
    here = os.path.dirname(os.path.abspath(path))
    kernel, image, init = (os.path.join(here, str(d.get(k) or "")) for k in ("kernel", "image", "init"))
    out = Guest(g["name"], os.path.basename(image), kernel, image, str(d.get("format", "ext2")), str(d.get("append") or ""), init if d.get("init") else "")
    if out.format not in ("ext2", "cpio") or (out.format == "cpio") != bool(out.append and out.init):
        raise ToolError("%s: format is ext2, or cpio together with append and init" % path)
    for f in [kernel, image] + ([init] if out.init else []):
        if not os.path.isfile(f):
            raise ToolError("%s names a file that is not there: %s" % (path, f))
    return out


# --- the tree into the image ------------------------------------------------------------------------------------------


def _into_ext2(image, files, out):
    """A copy of the image with `files` (guest path -> (kind, bytes)) added by one debugfs run; every time stamp is the build epoch."""
    from testkit import ext2img
    m = ext2img.mkext2()
    subprocess.run(["cp", "--sparse=always", image, out], check=True)
    with tempfile.TemporaryDirectory(prefix="coal-tree-") as d:
        lines, made = ["set_current_time @%d" % m.EPOCH], {"/"}
        for i, (path, (kind, data)) in enumerate(sorted(files.items())):
            try:
                m.check_guest_path(path)
                q = m.quoted(path)
                target = m.quoted(os.fsdecode(data)) if kind == "l" else ""
            except ValueError as e:
                raise ToolError("refused guest path: %s" % e)
            parts = path.split("/")
            for k in range(2, len(parts)):
                parent = "/".join(parts[:k])
                if parent not in made:
                    made.add(parent)
                    lines.append("mkdir " + m.quoted(parent))
            if kind == "l":
                lines.append("symlink %s %s" % (q, target))
                continue
            with open(os.path.join(d, str(i)), "wb") as f:
                f.write(data)
            lines += ["write %s %s" % (m.quoted(os.path.join(d, str(i))), q), "sif %s mode 0100%o" % (q, 0o755 if kind == "x" else 0o644),
                      "sif %s uid 0" % q, "sif %s gid 0" % q]
        r = m.debugfs(out, lines)
    trouble = [x for x in r.stderr.splitlines() if x and not x.startswith("debugfs 1.")]
    if r.returncode or trouble:
        raise ToolError("cannot put the tree into the image: " + "; ".join(trouble[:3]))


def _into_cpio(image, files, out):
    """The image followed by a second cpio archive with `files`: Linux unpacks one after the other."""
    def record(f, ino, name, mode, data):
        head = "070701" + "".join("%08X" % v for v in (ino, mode, 0, 0, 1, 1767225600, len(data), 0, 0, 0, 0, len(name) + 1, 0))
        text = head.encode() + name + b"\0"
        f.write(text + b"\0" * (-len(text) % 4) + data + b"\0" * (-len(data) % 4))
    shutil.copyfile(image, out)
    with open(out, "ab") as f:
        f.write(b"\0" * (-f.tell() % 512))
        made, n = set(), 0
        for path, (kind, data) in sorted(files.items()):
            parts = os.fsencode(path).strip(b"/").split(b"/")
            for k in range(1, len(parts)):
                if tuple(parts[:k]) not in made:
                    made.add(tuple(parts[:k]))
                    n += 1
                    record(f, n, b"/".join(parts[:k]), 0o40755, b"")
            n += 1
            record(f, n, b"/".join(parts), {"l": 0o120777, "x": 0o100755, "f": 0o100644}[kind], data)
        record(f, 0, b"TRAILER!!!", 0, b"")


# --- one run ------------------------------------------------------------------------------------------------------------


@dataclass
class Case:
    """Everything besides the tree and the guest that can change a verdict."""
    command: str
    seed: int = 1
    clock: str = CLOCK                  # UTC, at power-on
    env: dict = field(default_factory=dict)
    memory_mb: int = 256
    timeout_s: int = 600                # guest seconds: 15.6 million instructions each

    def check(self):
        def number(v, lo, hi):
            return isinstance(v, int) and not isinstance(v, bool) and lo <= v <= hi
        bad = [] if isinstance(self.command, str) and self.command.strip() and "\0" not in self.command else ["command"]
        bad += [n for n, lo, hi in (("seed", 0, 1 << 31), ("memory_mb", 64, 2048), ("timeout_s", 1, 7200)) if not number(getattr(self, n), lo, hi)]
        if not isinstance(self.clock, str) or not CLOCK_FORM.fullmatch(self.clock):
            bad.append("clock (like %s, UTC)" % CLOCK)
        if not isinstance(self.env, dict) or not all(isinstance(k, str) and isinstance(v, str) and ENV_NAME.fullmatch(k) and "\0" not in v
                                                     for k, v in self.env.items()):
            bad.append("env (names to strings)")
        if bad:
            raise ToolError("not usable: " + ", ".join(bad))
        return self

    def script(self):
        exports = "".join("export %s=%s\n" % (k, shlex.quote(v)) for k, v in sorted(self.env.items()))
        return "echo %s\n%s%scd %s\n%s\n" % (BEGIN, PRELUDE, exports, WORK, self.command)


@dataclass
class Outcome:
    exit_code: int                      # -1: killed by a signal or by the time limit
    timeout: bool
    output: str
    guest_insn: int                     # guest time over 64 ns: instructions executed, and the time the guest slept
    host_s: float = 0.0

    def claims(self):
        return {"exit_code": self.exit_code, "timeout": self.timeout, "guest_insn": self.guest_insn,
                "output_sha256": _sha(self.output.encode("utf-8", "replace")), "output_tail": self.output[-TAIL:]}

    def verdict(self):
        return (self.exit_code, self.timeout)

    def word(self):
        return "times out" if self.timeout else "passes" if self.exit_code == 0 else "fails (exit %d)" % self.exit_code


def _spec(qemu, guest, case, key=""):
    append = guest.append and "%s coal.seed=%d coal.budget=%d" % (guest.append, case.seed, case.timeout_s)
    return qemu.GuestSpec(argv=["/bin/sh", SCRIPT], memory_mb=case.memory_mb, budget_s=case.timeout_s, key=key, append=append,
                          start="base=%s,clock=vm" % case.clock)


def args_sha256(guest, case):
    """One hash over the QEMU command line, with names in place of this host's paths, and the script that the guest runs."""
    qemu = recorder._qemu()
    args = qemu.build_args(_spec(qemu, guest, case), "KERNEL", "IMAGE", "DIR", case.seed, ram_root=True)
    return _sha(json.dumps([args, case.script()]).encode())


def run(guest, tree, case):
    """The command's verdict on the tree. ToolError when there is none (the guest crashed or hung)."""
    case.check()
    qemu = recorder._qemu()
    t0 = time.monotonic()
    files = {WORK + "/" + p: v for p, v in tree.items()}
    files[SCRIPT] = ("f", case.script().encode())
    key = qemu.new_key()
    work = tempfile.mkdtemp(prefix="coal-verdict-")
    try:
        image = os.path.join(work, "root.img")
        if guest.format == "ext2":
            _into_ext2(guest.image, files, image)
        else:                                               # not on the command line: Linux feeds that to its random numbers
            files["/coal-key"] = ("f", key.encode() + b"\n")
            with open(guest.init, "rb") as f:
                files["/coal-init"] = ("x", f.read())
            _into_cpio(guest.image, files, image)
        r = qemu.run_guest(_spec(qemu, guest, case, key), guest.kernel, image, case.seed, workdir=work, ram_root=True)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    text = r.serial.replace("\r\n", "\n")
    end, begin = qemu.find_result(text, key), text.find(BEGIN + "\n")
    if end is None or begin < 0:
        raise ToolError("the guest gave no verdict: %s %s\n%s" % (r.verdict, r.detail, text[-600:]))
    output, timeout = text[begin + len(BEGIN) + 1:end.start()], end.group(3) == "1"
    if timeout:
        output = DUMP.sub("", output)
    return Outcome(int(end.group(1)), timeout, output.strip("\n"), r.guest_insn, time.monotonic() - t0)


# --- receipts -------------------------------------------------------------------------------------------------------------

GUEST_FIELDS = ("name", "image", "kernel_sha256", "image_sha256", "qemu", "e2fsprogs", "built_with", "args_sha256")
CASE_FIELDS = ("command", "seed", "clock", "env", "memory_mb", "timeout_s")
RUN_FIELDS = ("tree_sha256", "files", "exit_code", "timeout", "output_sha256", "output_tail", "guest_insn")


def with_overlay(base, tree, overlay):
    """`base` with the files of `tree` that `overlay` names (paths or directories): a new test on the old code."""
    out = dict(base)
    for name in overlay:
        n = os.path.normpath(name)
        hit = {p: v for p, v in tree.items() if p == n or p.startswith(n + "/")}
        if not hit:
            raise ToolError("overlay: the tree has no %s" % name)
        out = {p: v for p, v in out.items() if p != n and not p.startswith(n + "/")}
        out.update(hit)
    return out


def make_receipt(guest, case, runs, overlay=()):
    """runs: [(tree, Outcome)], one, or two for "on the base tree, on the tree"."""
    r = {"format": FORMAT, "kind": KIND, "guest": dict(guest.ids(), args_sha256=args_sha256(guest, case)),
         "case": {k: getattr(case, k) for k in CASE_FIELDS},
         "runs": [dict(outcome.claims(), tree_sha256=trees.digest(tree), files=len(tree)) for tree, outcome in runs]}
    if overlay:
        r["overlay"] = sorted(overlay)
    return r


def dump(receipt):
    return json.dumps(receipt, sort_keys=True, ensure_ascii=False, indent=1) + "\n"


def save(receipt, path=None):
    """Writes the receipt to `path`, or to a new file in ~/coal-bundles/receipts ($COAL_RECEIPT_DIR), and returns the path."""
    text = dump(receipt)
    if path is None:
        d = os.environ.get("COAL_RECEIPT_DIR") or os.path.join(os.path.expanduser("~"), "coal-bundles", "receipts")
        os.makedirs(d, mode=0o700, exist_ok=True)
        path = os.path.join(d, _sha(text.encode())[:16] + ".json")
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    return path


def load(path):
    try:
        with open(path, encoding="utf-8") as f:
            return check_form(json.loads(f.read(1 << 20)))
    except (OSError, ValueError) as e:
        raise ToolError("not a receipt: %s (%s)" % (path, e))


def check_form(r):
    """A receipt comes from somebody else: every field is there, is usable, and nothing else is in it. Returns the receipt."""
    def fields(where, d, names, optional=()):
        if not isinstance(d, dict):
            raise ToolError("not a receipt: %s is not an object" % (where or "it"))
        wrong = sorted(set(names) - set(d)) + sorted(set(d) - set(names) - set(optional))
        if wrong:
            raise ToolError("not a receipt: %s%s is missing or unknown" % (where and where + ".", wrong[0]))
    fields("", r, ("format", "kind", "guest", "case", "runs"), ("overlay",))
    if r["format"] != FORMAT or r["kind"] != KIND:
        raise ToolError("not a receipt this version reads (format %r, kind %r)" % (r["format"], r["kind"]))
    fields("guest", r["guest"], GUEST_FIELDS)
    fields("case", r["case"], CASE_FIELDS)
    if not isinstance(r["runs"], list) or len(r["runs"]) not in (1, 2):
        raise ToolError("not a receipt: runs holds one or two runs")
    for i, x in enumerate(r["runs"]):
        fields("runs[%d]" % i, x, RUN_FIELDS)
    if not isinstance(r.get("overlay", []), list) or not all(isinstance(p, str) for p in r.get("overlay", [])):
        raise ToolError("not a receipt: overlay is a list of paths")
    if r.get("overlay") and len(r["runs"]) != 2:
        raise ToolError("not a receipt: an overlay needs two runs")
    Case(**r["case"]).check()
    return r


def differs(name, claimed, seen):
    def short(v):
        text = json.dumps(v, ensure_ascii=True)
        return text if len(text) <= 100 else text[:97] + "..."
    return "%s: the receipt says %s, here it is %s" % (name, short(claimed), short(seen))


def verify(r, guest, tree, base=None):
    """Runs a receipt that check_form has passed on the checker's own guest and trees. {"same": True | False | None, "differences": [...], "notes": [...], "runs":
    [Outcome]}; None means that it could not be checked here (another kernel, image or QEMU)."""
    case = Case(**r["case"]).check()
    out = {"same": None, "differences": [], "notes": [], "runs": []}
    ids = guest.ids()
    out["differences"] = [differs("guest." + k, r["guest"][k], ids[k]) for k in ("name", "image", "kernel_sha256", "image_sha256") if r["guest"][k] != ids[k]]
    if out["differences"]:
        out["notes"].append("this machine starts another guest than the receipt names, so nothing was run")
        if r["guest"]["built_with"] != ids["built_with"]:
            out["notes"].append("other build tools may be the reason: " + differs("guest.built_with", r["guest"]["built_with"], ids["built_with"]))
        return out
    if len(r["runs"]) == 2 and base is None:
        raise ToolError("this receipt compares two trees: give the older one with --base DIR (or DIR@REV)")
    if r["guest"]["args_sha256"] != args_sha256(guest, case):
        out["differences"].append(differs("guest.args_sha256", r["guest"]["args_sha256"], args_sha256(guest, case)) +
                                  " (command, seed, clock, env, memory_mb or timeout_s was edited, or this version starts guests in another way)")
    sides = [tree] if len(r["runs"]) == 1 else [with_overlay(base, tree, r.get("overlay", [])), tree]
    for i, (side, claim) in enumerate(zip(sides, r["runs"])):
        at = "runs[%d]." % i
        for name, seen in (("tree_sha256", trees.digest(side)), ("files", len(side))):
            if claim[name] != seen:
                out["differences"].append(differs(at + name, claim[name], seen))
    if out["differences"]:
        out["same"] = False
        out["notes"].append("the inputs are not the ones the receipt names, so nothing was run")
        return out
    for i, (side, claim) in enumerate(zip(sides, r["runs"])):
        o = run(guest, side, case)
        out["runs"].append(o)
        seen = o.claims()
        out["differences"] += [differs("runs[%d].%s" % (i, k), claim[k], seen[k]) for k in seen if claim[k] != seen[k] or type(claim[k]) is not type(seen[k])]
    other = [k for k in ("qemu", "e2fsprogs") if r["guest"][k] != ids[k]]
    out["notes"] += [differs("guest." + k, r["guest"][k], ids[k]) for k in other]
    if other and out["differences"]:
        out["notes"].append("another QEMU may count differently, and another e2fsprogs may lay out the files differently, so this does not show that the receipt is wrong")
        return out
    out["same"] = not out["differences"]
    return out
