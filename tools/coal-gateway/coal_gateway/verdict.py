"""A test verdict that can be computed again: one command on one source tree in a fresh one-CPU guest, with nothing from the host.

    run(coal_guest(build), tree, Case("python3 -m pytest -q"))  ->  Outcome (exit code, output, guest instruction count)
    make_receipt(...)  ->  about 1 KB of JSON                    verify(receipt, ...)  ->  {"same": bool, "differences": [...]}

The tree goes into the RAM root before power-on. There is no recording, no network and no input, the clock starts at a fixed time and counts
instructions (QEMU TCG with -icount), and the random numbers come from a seed. So the same inputs give the same bits; that is QEMU's
doing, and it holds for another kernel too: a Guest is a kernel, an image and a command line (see guest_from_file).
A receipt is a claim, not a proof: verify() takes nothing from it but names, and runs the command on the checker's own files."""
import datetime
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
MAX_RECEIPT = 1 << 20                   # characters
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


def _released_guest(build_dir, image):
    """The guest of an unpacked release (tools/release/make_release.py), or None: its kernel and images are used as they are, so two
    people with the same release have the same bytes whatever tools they have. The files are checked against the list each time."""
    path = os.path.join(build_dir, "release.json")
    if not os.path.exists(path):
        return None
    try:
        with open(path) as f:
            d = json.load(f)
        files = {n: os.path.join(build_dir, d["verdict"][n]["file"]) for n in ("kernel", image)}
        for n, p in files.items():
            if recorder.sha256_file(p) != d["verdict"][n]["sha256"]:
                raise ToolError("%s is damaged: it does not have the SHA-256 in release.json. Unpack the release again" % p)
        return Guest("coal", image, files["kernel"], files[image], built_with=d["verdict"]["built_with"])
    except (OSError, ValueError, KeyError, TypeError) as e:
        raise ToolError("this release is incomplete (%s: %s). Unpack it again" % (type(e).__name__, e))


def coal_guest(build_dir, image="python"):
    """Coal's kernel (bare_elf) with a prepared base image: the build's pristine disk, made smaller, plus Python 3.12 and pytest
    ("python"). Both are kept in ~/.cache/coal-verdict under the hash of what they are made from. A release brings them along."""
    recorder._qemu()
    if image not in IMAGES:
        raise ToolError("unknown image %r (known: %s; for another one describe a guest in a file)" % (image, ", ".join(IMAGES)))
    released = _released_guest(build_dir, image)
    if released:
        return released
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
    if any("Could not allocate" in x for x in trouble):
        size = sum(len(data) for _, data in files.values())
        raise NoVerdict("the tree does not fit into the image: %d files with %.1f MiB (the python image has room for about 11,000 files and 50 MiB)" % (len(files), size / (1 << 20)))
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


SEEDS = (0, 1 << 31)


def bad_number(name, v, lo, hi):
    """What is wrong with a whole number, or None."""
    return None if isinstance(v, int) and not isinstance(v, bool) and lo <= v <= hi else "%s (a whole number from %d to %d, not %s)" % (name, lo, hi, json.dumps(v, default=str)[:40])


def bad_clock(name, v):
    """What is wrong with a start time, or None. The 30th of February has the right form and is none."""
    try:
        if isinstance(v, str) and CLOCK_FORM.fullmatch(v) and datetime.datetime.fromisoformat(v):
            return None
    except ValueError:
        pass
    return "%s (a time that exists, in UTC and without a zone, like %s, not %s)" % (name, CLOCK, json.dumps(v, default=str)[:40])


def _is_text(v):
    """A string that can go into a UTF-8 file and a shell script."""
    try:
        return isinstance(v, str) and b"\0" not in v.encode()
    except UnicodeEncodeError:
        return False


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
        """ToolError that names every unusable field and says what is allowed."""
        bad = [] if _is_text(self.command) and self.command.strip() else ["command (text that is not empty)"]
        bad += filter(None, [bad_number("seed", self.seed, *SEEDS), bad_number("memory_mb", self.memory_mb, 64, 2048), bad_number("timeout_s", self.timeout_s, 1, 7200),
                             bad_clock("clock", self.clock)])
        if not isinstance(self.env, dict) or not all(isinstance(k, str) and ENV_NAME.fullmatch(k) and _is_text(v) for k, v in self.env.items()):
            bad.append("env (names to strings)")
        if bad:
            raise ToolError("not usable: " + ", ".join(bad))
        return self

    def script(self):
        exports = "".join("export %s=%s\n" % (k, shlex.quote(v)) for k, v in sorted(self.env.items()))
        return "echo %s\n%s%scd %s\n%s\n" % (BEGIN, PRELUDE, exports, WORK, self.command)


class NoVerdict(ToolError):
    """The guest crashed, hung or could not hold the tree: neither a pass nor a failure of the command."""


@dataclass
class Outcome:
    exit_code: int                      # -1: killed by a signal or by the time limit
    timeout: bool
    output: str
    guest_insn: int                     # guest time over 64 ns: instructions executed, and the time the guest slept
    host_s: float = 0.0                 # without waited_s
    waited_s: float = 0.0               # for the slot: one guest runs at a time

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


def run(guest, tree, case, waiting=None):
    """The command's verdict on the tree. NoVerdict when there is none (the guest crashed or hung). waiting(): called when another guest has
    the slot, before the wait."""
    case.check()
    qemu = recorder._qemu()
    t0 = time.monotonic()
    files = {WORK + "/" + p: v for p, v in tree.items()}
    files[SCRIPT] = ("f", case.script().encode())
    key = qemu.new_key()
    # QEMU's sockets lie in this directory, and a socket's path has at most 107 bytes.
    work = tempfile.mkdtemp(prefix="coal-verdict-", dir="/tmp" if len(os.fsencode(tempfile.gettempdir())) > 70 else None)
    try:
        image = os.path.join(work, "root.img")
        if guest.format == "ext2":
            _into_ext2(guest.image, files, image)
        else:                                               # not on the command line: Linux feeds that to its random numbers
            files["/coal-key"] = ("f", key.encode() + b"\n")
            with open(guest.init, "rb") as f:
                files["/coal-init"] = ("x", f.read())
            _into_cpio(guest.image, files, image)
        with qemu.slots.acquire("verdict", waiting=waiting) as slot:
            waited = slot.waited
            r = qemu.run_guest(_spec(qemu, guest, case, key), guest.kernel, image, case.seed, workdir=work, ram_root=True, slot=slot)
    finally:
        shutil.rmtree(work, ignore_errors=True)
    text = r.serial.replace("\r\n", "\n")
    end, begin = qemu.find_result(text, key), text.find(BEGIN + "\n")
    if end is None or begin < 0:
        raise NoVerdict("the guest gave no verdict: %s %s\n%s" % (r.verdict, r.detail, text[-600:]))
    output, timeout = text[begin + len(BEGIN) + 1:end.start()], end.group(3) == "1"
    if timeout:
        output = DUMP.sub("", output)
    return Outcome(int(end.group(1)), timeout, output.strip("\n"), r.guest_insn, time.monotonic() - t0 - waited, waited)


# --- receipts -------------------------------------------------------------------------------------------------------------

GUEST_FIELDS = ("name", "image", "kernel_sha256", "image_sha256", "qemu", "e2fsprogs", "built_with", "args_sha256")
CASE_FIELDS = ("command", "seed", "clock", "env", "memory_mb", "timeout_s")
RUN_FIELDS = ("tree_sha256", "files", "left_out", "left_out_sha256", "exit_code", "timeout", "output_sha256", "output_tail", "guest_insn")


def with_overlay(base, tree, overlay):
    """`base` with the files of `tree` that `overlay` names (paths or directories): a new test on the old code."""
    left = dict(getattr(base, "left_out", {}))
    out, missing = dict(base), getattr(tree, "left_out", {})
    for name in overlay:
        n = os.path.normpath(name)

        def under(p, n=n):
            return p == n or p.startswith(n + "/")
        hit = {p: v for p, v in tree.items() if under(p)}
        if not hit:
            why = next((w for p, w in sorted(missing.items()) if under(p)), None)
            raise ToolError("overlay: the tree has no %s%s" % (name, " (left out: %s)" % why if why else ""))
        out = {p: v for p, v in out.items() if not under(p)}
        out.update(hit)
        left = dict({p: w for p, w in left.items() if not under(p)}, **{p: w for p, w in missing.items() if under(p)})
    return trees.Tree(out, left, getattr(base, "ignored", ()), getattr(base, "secrets", "all"))


def used_overlay(base, tree, overlay):
    """The paths of `overlay` in their shortest form, sorted, without those that change nothing: what a receipt lists."""
    names = sorted({os.path.normpath(n) for n in overlay})
    want = trees.digest(with_overlay(base, tree, names))
    for name in list(names):
        rest = [n for n in names if n != name]
        if trees.digest(with_overlay(base, tree, rest)) == want:
            names = rest
    return names


def make_receipt(guest, case, runs, overlay=()):
    """runs: [(tree, Outcome)], one, or two for "on the base tree, on the tree". overlay: from used_overlay()."""
    r = {"format": FORMAT, "kind": KIND, "guest": dict(guest.ids(), args_sha256=args_sha256(guest, case)),
         "case": {k: getattr(case, k) for k in CASE_FIELDS}, "secrets_filter": getattr(runs[-1][0], "secrets", "all"),
         "runs": [dict(outcome.claims(), **tree_claims(tree)) for tree, outcome in runs]}
    if overlay:
        r["overlay"] = list(overlay)
    return r


def tree_claims(tree):
    return dict(trees.left_out_claims(tree), tree_sha256=trees.digest(tree), files=len(tree))


def dump(receipt):
    return json.dumps(receipt, sort_keys=True, ensure_ascii=False, indent=1) + "\n"


def receipt_dir():
    return os.environ.get("COAL_RECEIPT_DIR") or os.path.join(os.path.expanduser("~"), "coal-bundles", "receipts")


def save(receipt, path=None):
    """Writes the receipt to `path`, or to a new file in ~/coal-bundles/receipts ($COAL_RECEIPT_DIR), and returns the path."""
    text = dump(receipt)
    if path is None:
        d = receipt_dir()
        os.makedirs(d, mode=0o700, exist_ok=True)
        path = os.path.join(d, _sha(text.encode())[:16] + ".json")
    with open(path, "w", encoding="utf-8") as f:
        f.write(text)
    return path


def inside(path, spec):
    """The name of the file `path` in the tree `spec`, or None: a commit does not change with the directory."""
    top, rev = trees.split(spec)
    name = os.path.relpath(os.path.realpath(path), os.path.realpath(top))
    return None if rev is not None or name.split(os.sep)[0] == ".." else name


def out_of_the_trees(path, specs):
    """ToolError when a receipt written to `path` would lie in a directory that is tested: it would then be a file of that tree, and
    checking it there would find another tree than the one it names."""
    for spec in filter(None, specs):
        if inside(path, spec) is not None:
            raise ToolError("the receipt would lie inside the tree %s and change it: write it somewhere else" % spec)


def _no_twice(pairs):
    out = dict(pairs)
    if len(out) != len(pairs):
        names = [k for k, _ in pairs]
        raise ValueError("the field %r is there twice" % next(k for k in names if names.count(k) > 1))
    return out


def load(path):
    """A receipt from a file. Nothing in the file may escape the check: not a second value for a field, and not what follows after 1 MiB."""
    try:
        with open(path, encoding="utf-8") as f:
            text = f.read(MAX_RECEIPT + 1)
        if len(text) > MAX_RECEIPT:
            raise ValueError("more than %d characters" % MAX_RECEIPT)
        return check_form(json.loads(text, object_pairs_hook=_no_twice))
    except (OSError, ValueError, RecursionError) as e:
        raise ToolError("not a receipt: %s (%s)" % (path, e))


def _is_hash(v):
    return isinstance(v, str) and re.fullmatch("[0-9a-f]{64}", v) is not None


def _is_count(v):
    return type(v) is int and 0 <= v < 1 << 63


def _is_name(v):
    return isinstance(v, str) and len(v) <= 300


KINDS_OF = {"tree_sha256": _is_hash, "files": _is_count, "left_out": _is_count, "left_out_sha256": lambda v: v == "" or _is_hash(v), "output_sha256": _is_hash,
            "exit_code": lambda v: type(v) is int and -1 <= v <= 255, "timeout": lambda v: type(v) is bool, "guest_insn": _is_count,
            "output_tail": lambda v: isinstance(v, str) and len(v) <= TAIL,
            "kernel_sha256": _is_hash, "image_sha256": _is_hash, "args_sha256": _is_hash,
            "name": _is_name, "image": _is_name, "qemu": _is_name, "e2fsprogs": _is_name, "built_with": _is_name}


def check_form(r):
    """A receipt comes from somebody else: every field is there, has the right type, and nothing else is in it. Returns the receipt."""
    def fields(where, d, names, optional=()):
        if not isinstance(d, dict):
            raise ToolError("not a receipt: %s is not an object" % (where or "it"))
        at = where and where + "."
        wrong = sorted(set(names) - set(d)) + sorted(set(d) - set(names) - set(optional))
        if wrong:
            raise ToolError("not a receipt: %s%s is missing or unknown" % (at, wrong[0]))
        for k in names:
            if k in KINDS_OF and not KINDS_OF[k](d[k]):
                raise ToolError("not a receipt: %s%s has a value that no receipt has" % (at, k))
    fields("", r, ("format", "kind", "guest", "case", "runs", "secrets_filter"), ("overlay",))
    if type(r["format"]) is not int or r["format"] != FORMAT or r["kind"] != KIND:
        raise ToolError("not a receipt this version reads (format %r, kind %r)" % (r["format"], r["kind"]))
    if r["secrets_filter"] not in ("all", "untracked"):
        raise ToolError("not a receipt: secrets_filter is all or untracked")
    fields("guest", r["guest"], GUEST_FIELDS)
    fields("case", r["case"], CASE_FIELDS)
    if not isinstance(r["runs"], list) or len(r["runs"]) not in (1, 2):
        raise ToolError("not a receipt: runs holds one or two runs")
    for i, x in enumerate(r["runs"]):
        fields("runs[%d]" % i, x, RUN_FIELDS)
    if "overlay" in r and not (isinstance(r["overlay"], list) and r["overlay"] and all(isinstance(p, str) for p in r["overlay"])):
        raise ToolError("not a receipt: overlay is a list of paths")
    if "overlay" in r and len(r["runs"]) != 2:
        raise ToolError("not a receipt: an overlay needs two runs")
    Case(**r["case"]).check()
    return r


def differs(name, claimed, seen):
    def short(v):
        text = json.dumps(v, ensure_ascii=True)
        return text if len(text) <= 100 else text[:97] + "..."
    return "%s: the receipt says %s, here it is %s" % (name, short(claimed), short(seen))


def verify(r, guest, tree, base=None, waiting=None):
    """Runs a receipt that check_form has passed on the checker's own guest and trees. {"same": True | False | None, "differences": [...],
    "unchecked": [...], "notes": [...], "runs": [Outcome], "receipt": r}. None: it could not be checked here (another kernel, image, QEMU
    or e2fsprogs). `unchecked`: claims about the author's machine that are not true here and that no run can confirm."""
    case = Case(**r["case"]).check()
    out = {"same": None, "differences": [], "unchecked": [], "notes": [], "runs": [], "other_verdict": False, "receipt": r}
    ids = guest.ids()

    def machine(*names):
        return [differs("guest." + k, r["guest"][k], ids[k]) for k in names if r["guest"][k] != ids[k]]
    out["differences"] = machine("name", "image", "kernel_sha256", "image_sha256")
    if out["differences"]:
        out["notes"].append("this machine starts another guest than the receipt names, so nothing was run")
        out["notes"] += ["other build tools may be the reason: " + d for d in machine("built_with")]
        return out
    out["unchecked"] = machine("qemu", "e2fsprogs", "built_with")
    if len(r["runs"]) == 2 and base is None:
        raise ToolError("this receipt compares two trees: name the older one too (base_tree; on the command line --base DIR or DIR@REV)")
    if len(r["runs"]) == 1 and base is not None:
        raise ToolError("this receipt is about one tree: leave the older one out")
    if r["guest"]["args_sha256"] != args_sha256(guest, case):
        out["differences"].append(differs("guest.args_sha256", r["guest"]["args_sha256"], args_sha256(guest, case)) +
                                  " (command, seed, clock, env, memory_mb or timeout_s was edited, or this version starts guests in another way)")
    overlay = r.get("overlay", [])
    if overlay and used_overlay(base, tree, overlay) != overlay:
        out["differences"].append(differs("overlay", overlay, used_overlay(base, tree, overlay)))
    sides = [tree] if len(r["runs"]) == 1 else [with_overlay(base, tree, overlay), tree]
    for i, (side, claim) in enumerate(zip(sides, r["runs"])):
        seen = tree_claims(side)
        out["differences"] += [differs("runs[%d].%s" % (i, k), claim[k], seen[k]) for k in ("tree_sha256", "files") if claim[k] != seen[k]]
        out["unchecked"] += [differs("runs[%d].%s" % (i, k), claim[k], seen[k]) for k in ("left_out", "left_out_sha256") if claim[k] != seen[k]]
    here = getattr(tree, "secrets", "all")
    if r["secrets_filter"] != here:
        out["unchecked"].append(differs("secrets_filter", r["secrets_filter"], here))
    if out["differences"]:
        out["same"] = False
        out["notes"].append("the inputs are not the ones the receipt names, so nothing was run")
        if r["secrets_filter"] == "untracked" and here == "all":
            out["notes"].append("this check withholds files that look like secrets even when git tracks them, and the author's did not: `tools/coal verify` reads them")
        return out
    for i, (side, claim) in enumerate(zip(sides, r["runs"])):
        o = run(guest, side, case, waiting)
        out["runs"].append(o)
        seen = o.claims()
        wrong = [k for k in seen if claim[k] != seen[k]]
        out["differences"] += [differs("runs[%d].%s" % (i, k), claim[k], seen[k]) for k in wrong]
        out["other_verdict"] |= "exit_code" in wrong or "timeout" in wrong
    other = machine("qemu", "e2fsprogs")
    if other and out["differences"]:
        out["notes"].append("another QEMU may count differently, and another e2fsprogs may lay out the files differently, so this does not show that the receipt was edited")
    out["same"] = True if not out["differences"] else None if other and not out["other_verdict"] else False
    return out
