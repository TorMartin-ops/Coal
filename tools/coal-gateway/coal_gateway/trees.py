"""A source tree as a verdict sees it: path -> (kind, bytes), read from a directory or from a git commit, and its hash.

    read("/work/app")          -> the files git would list (tracked, or new and not ignored); every file when it is no repository
    read("/work/app@HEAD~1")   -> the files of that commit
    digest(tree)               -> SHA-256 over the sorted list "kind sha256 path"

Two people with the same sources must get the same hash, so nothing of the host counts: no times, owners, caches or ignored files.
What else is missing from the tree is in tree.left_out with the reason: submodules, links that leave the tree, and what the secrets
filter of the context mounts withholds."""
import fnmatch
import hashlib
import os
import stat
import subprocess

from . import context
from .errors import ToolError

EXCLUDE = (".git", "__pycache__", "*.pyc", ".pytest_cache")
MAX_BYTES = 256 << 20
KINDS = {"100644": "f", "100664": "f", "100755": "x", "120000": "l"}         # f: file, x: executable file, l: symbolic link


class Tree(dict):
    """path -> (kind, bytes), and what is not in it: left_out (path -> reason) and ignored (paths that git ignores). `secrets`: see read()."""

    def __init__(self, files=(), left_out=None, ignored=(), secrets="all"):
        super().__init__(files)
        self.left_out, self.ignored, self.secrets = dict(left_out or {}), list(ignored), secrets


def _git(top, *args, **kw):
    """git without what a repository's own configuration could make it run, and without the caller's GIT_* variables."""
    env = {k: v for k, v in os.environ.items() if not k.startswith("GIT_")}
    return subprocess.run(["git", "-c", "core.fsmonitor=false", "-c", "core.quotePath=false", "-C", top] + list(args),
                          capture_output=True, env=dict(env, GIT_NO_LAZY_FETCH="1", GIT_OPTIONAL_LOCKS="0"), **kw)


def _need(r, what):
    if r.returncode:
        raise ToolError("%s: %s" % (what, (r.stderr.decode("utf-8", "replace").strip().splitlines() or ["git failed"])[-1]))
    return r.stdout


def _is_repository(top):
    try:
        r = _git(top, "rev-parse", "--is-inside-work-tree")
    except OSError:                                     # no git on this host
        return False
    if b"dubious ownership" in r.stderr:                # reading it as plain files would give another hash without a word
        raise ToolError("git refuses to read %s: it belongs to another user (see git's safe.directory)" % top)
    return r.stdout.strip() == b"true"


def split(spec):
    """"DIR" -> (DIR, None); "DIR@REV" -> (DIR, REV) unless a directory has that very name."""
    if os.path.isdir(spec) or "@" not in spec:
        return spec, None
    top, rev = spec.rsplit("@", 1)
    return top, rev


def _cached(path):
    return any(fnmatch.fnmatchcase(p, x) for p in path.split("/") for x in EXCLUDE)


def _why_not(path, kind, data, tracked, secrets):
    """Why a file does not belong to the tree, or None."""
    if _cached(path):
        return "cache"
    if secrets == "all" or not tracked:
        why = context.denied(path, False)
        if why:
            return why
    target = os.fsdecode(data) if kind == "l" else ""
    if target.startswith("/") or os.path.normpath(os.path.join(os.path.dirname(path), target)).split("/")[0] == "..":
        return "link that leaves the tree"
    return None


def _from_commit(top, rev, roots):
    if not _is_repository(top):
        raise ToolError("%s is not a git repository, so it has no revision %r" % (top, rev))
    common = os.path.realpath(os.path.join(top, os.fsdecode(_need(_git(top, "rev-parse", "--git-common-dir"), top).strip())))
    if roots is not None and not any(common.startswith(os.path.realpath(r) + os.sep) for r in roots):
        raise ToolError("the repository of %s lies outside the allowed roots" % top)
    commit = _need(_git(top, "rev-parse", "--verify", "--end-of-options", rev + "^{commit}"), "revision %r" % rev).decode().strip()
    rows = [r.split(b"\t", 1) for r in _need(_git(top, "ls-tree", "-r", "-z", commit), rev).split(b"\0") if r]
    rows = [(meta.decode().split(), os.fsdecode(path)) for meta, path in rows]
    left_out = {path: "submodule" for m, path in rows if m[0] not in KINDS}
    rows = [(KINDS[m[0]], m[2], path) for m, path in rows if m[0] in KINDS]
    out = _need(_git(top, "cat-file", "--batch", input="".join(sha + "\n" for _, sha, _ in rows).encode()), rev)
    files, at = {}, 0
    for kind, _, path in rows:
        end = out.index(b"\n", at)
        size = int(out[at:end].split()[2])
        files[path] = (kind, out[end + 1:end + 1 + size])
        at = end + 1 + size + 1
    return files, left_out, set(files), []


def _listed(top, left_out):
    """What git says about a working tree: (paths to read, the tracked ones among them with the kind that git knows, ignored paths)."""
    def ls(*args):
        return [os.fsdecode(p) for p in _need(_git(top, "ls-files", "-z", *args), top).split(b"\0") if p]
    tracked = {}
    for row in ls("-t", "-s"):
        meta, path = row.split("\t", 1)
        tag, mode = meta.split()[:2]
        if mode not in KINDS:
            left_out[path] = "submodule"
        elif tag == "S" and not os.path.lexists(os.path.join(top, path)):
            left_out[path] = "not checked out (sparse checkout)"
        else:
            tracked[path] = KINDS[mode]
    paths = set(tracked)
    for path in ls("-o", "--exclude-standard"):
        if path.endswith("/"):
            left_out[path.rstrip("/")] = "another git repository"
        else:
            paths.add(path)
    return paths, tracked, [p for p in ls("-o", "-i", "--exclude-standard", "--directory") if not _cached(p.rstrip("/"))]


def _walked(top, left_out):
    """Every path below a directory that is no repository."""
    paths = set()

    def fail(e):
        raise ToolError("cannot read all of %s: %s" % (top, e))
    for root, dirs, files in os.walk(top, onerror=fail):
        rel = os.path.relpath(root, top)
        if not dirs and not files and rel != ".":
            left_out[rel] = "empty directory"
        for name in list(dirs):
            path = name if rel == "." else os.path.join(rel, name)
            why = None if _cached(path) else context.denied(path, True)
            if os.path.islink(os.path.join(root, name)):
                files.append(name)
            elif why:
                left_out[path] = why
            if why or _cached(path) or os.path.islink(os.path.join(root, name)):
                dirs.remove(name)
        paths.update(name if rel == "." else os.path.join(rel, name) for name in files)
    return paths


def _from_directory(top, secrets):
    left_out, tracked, ignored, no_modes, no_links = {}, {}, [], False, False
    if _is_repository(top):
        paths, tracked, ignored = _listed(top, left_out)
        # A file system without executable bits or links (Windows, FAT): git takes them from the index then, and calls the tree clean.
        no_modes, no_links = (_git(top, "config", "--type=bool", key).stdout.strip() == b"false" for key in ("core.fileMode", "core.symlinks"))
    else:
        paths = _walked(top, left_out)
    files, total = {}, 0
    for path in sorted(paths):
        full = os.path.join(top, path)
        try:
            st = os.lstat(full)
            if stat.S_ISLNK(st.st_mode):
                files[path] = ("l", os.fsencode(os.readlink(full)))
            elif not stat.S_ISREG(st.st_mode):
                left_out[path] = "neither a file nor a link"
            elif _why_not(path, "f", b"", path in tracked, secrets):
                files[path] = ("f", b"")                     # read() leaves it out: its content is not looked at
            else:
                total += st.st_size
                if total > MAX_BYTES:
                    raise ToolError("the tree holds more than %d MiB" % (MAX_BYTES >> 20))
                with open(full, "rb") as f:
                    kind, known = "x" if st.st_mode & 0o100 else "f", tracked.get(path)
                    if no_links and known == "l" or no_modes and known in ("x", "f"):
                        kind = known
                    files[path] = (kind, f.read())
        except FileNotFoundError:
            continue                                    # tracked by git, deleted in the working tree
        except OSError as e:
            raise ToolError("cannot read %s: %s" % (full, e.strerror))
    return files, left_out, tracked, ignored


def read(spec, roots=None, secrets=None):
    """The tree that `spec` names. `roots`: the directories it must lie in (None: anywhere, for a person's own command line).
    `secrets`: which files the secrets filter looks at, "all" or only those that git does not track, "untracked". An agent's tools
    (roots given) always use "all"."""
    secrets = "all" if roots is not None else secrets or "untracked"
    top, rev = split(spec)
    if not os.path.isdir(top):
        raise ToolError("%s is not a directory" % top)
    top = context.allowed_root(top, roots) if roots is not None else os.path.realpath(top)
    files, left_out, tracked, ignored = _from_directory(top, secrets) if rev is None else _from_commit(top, rev, roots)
    tree = Tree(left_out=left_out, ignored=ignored, secrets=secrets)
    for path, (kind, data) in files.items():
        why = _why_not(path, kind, data, path in tracked, secrets)
        if why is None:
            tree[path] = (kind, data)
        elif why != "cache" or path in tracked:
            tree.left_out[path] = why
    if not tree:
        raise ToolError("%s has no files to test (ignored files and secrets are left out)" % spec)
    return tree


def digest(tree):
    """Fields end with a zero byte, which no path can hold: a line feed in a name cannot make two trees look alike."""
    h = hashlib.sha256()
    for path, (kind, data) in sorted((os.fsencode(path), entry) for path, entry in tree.items()):          # its bytes on the disk, whatever the locale
        h.update(("%s %s " % (kind, hashlib.sha256(data).hexdigest())).encode() + path + b"\0")
    return h.hexdigest()


def left_out_claims(tree):
    """What a receipt says about the files that were left out: how many, and a hash of their names, "" for none (not of their contents: they may be secrets)."""
    names = sorted(os.fsencode(n) for n in getattr(tree, "left_out", {}))
    return {"left_out": len(names), "left_out_sha256": names and hashlib.sha256(b"".join(n + b"\0" for n in names)).hexdigest() or ""}
