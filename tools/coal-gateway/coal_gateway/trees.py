"""A source tree as a verdict sees it: path -> (kind, bytes), read from a directory or from a git commit, and its hash.

    read("/work/app")          -> the files git would list (tracked, or new and not ignored); every file when it is no repository
    read("/work/app@HEAD~1")   -> the files of that commit
    digest(tree)               -> SHA-256 over the sorted list "kind sha256 path"

Two people with the same sources must get the same hash, so nothing of the host counts: no times, owners, caches or ignored files.
What the secrets filter of the context mounts withholds is left out here too."""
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


def _wanted(path, kind, data):
    """Whether a file belongs to the tree: no cache, no secret, no link that leaves the tree."""
    if any(fnmatch.fnmatchcase(p, x) for p in path.split("/") for x in EXCLUDE) or context.denied(path, False):
        return False
    target = os.fsdecode(data) if kind == "l" else ""
    return not target.startswith("/") and os.path.normpath(os.path.join(os.path.dirname(path), target)).split("/")[0] != ".."


def _from_commit(top, rev, roots):
    if not _is_repository(top):
        raise ToolError("%s is not a git repository, so it has no revision %r" % (top, rev))
    common = os.path.realpath(os.path.join(top, os.fsdecode(_need(_git(top, "rev-parse", "--git-common-dir"), top).strip())))
    if roots is not None and not any(common.startswith(os.path.realpath(r) + os.sep) for r in roots):
        raise ToolError("the repository of %s lies outside the allowed roots" % top)
    commit = _need(_git(top, "rev-parse", "--verify", "--end-of-options", rev + "^{commit}"), "revision %r" % rev).decode().strip()
    rows = [r.split(b"\t", 1) for r in _need(_git(top, "ls-tree", "-r", "-z", commit), rev).split(b"\0") if r]
    rows = [(meta.decode().split(), os.fsdecode(path)) for meta, path in rows]
    rows = [(KINDS[m[0]], m[2], path) for m, path in rows if m[0] in KINDS]                 # a submodule has no files here
    out = _need(_git(top, "cat-file", "--batch", input="".join(sha + "\n" for _, sha, _ in rows).encode()), rev)
    tree, at = {}, 0
    for kind, _, path in rows:
        end = out.index(b"\n", at)
        size = int(out[at:end].split()[2])
        tree[path] = (kind, out[end + 1:end + 1 + size])
        at = end + 1 + size + 1
    return tree


def _from_directory(top):
    if _is_repository(top):
        paths = {os.fsdecode(p) for p in _need(_git(top, "ls-files", "-z", "-co", "--exclude-standard"), top).split(b"\0") if p}
    else:
        seen = context.scan(top, exclude=EXCLUDE)
        if set(seen["skipped"]) - {"excluded", "symlink leaving the root"}:
            raise ToolError("cannot read all of %s: %s" % (top, ", ".join(sorted(seen["skipped"]))))
        paths = {e["path"] for e in seen["entries"]}
    tree, total = {}, 0
    for path in sorted(paths):
        full = os.path.join(top, path)
        try:
            st = os.lstat(full)
            if stat.S_ISLNK(st.st_mode):
                tree[path] = ("l", os.fsencode(os.readlink(full)))
            elif stat.S_ISREG(st.st_mode) and _wanted(path, "f", b""):
                total += st.st_size
                if total > MAX_BYTES:
                    raise ToolError("the tree holds more than %d MiB" % (MAX_BYTES >> 20))
                with open(full, "rb") as f:
                    tree[path] = ("x" if st.st_mode & 0o100 else "f", f.read())
        except FileNotFoundError:
            continue                                    # tracked by git, deleted in the working tree
        except OSError as e:
            raise ToolError("cannot read %s: %s" % (full, e.strerror))
    return tree


def read(spec, roots=None):
    """The tree that `spec` names. `roots`: the directories it must lie in (None: anywhere, for a person's own command line)."""
    top, rev = split(spec)
    if not os.path.isdir(top):
        raise ToolError("%s is not a directory" % top)
    top = context.allowed_root(top, roots) if roots is not None else os.path.realpath(top)
    tree = _from_directory(top) if rev is None else _from_commit(top, rev, roots)
    tree = {p: (kind, data) for p, (kind, data) in tree.items() if _wanted(p, kind, data)}
    if not tree:
        raise ToolError("%s has no files to test (ignored files and secrets are left out)" % spec)
    return tree


def digest(tree):
    lines = ["%s %s %s\n" % (kind, hashlib.sha256(data).hexdigest(), path) for path, (kind, data) in sorted(tree.items())]
    return hashlib.sha256("".join(lines).encode("utf-8", "surrogateescape")).hexdigest()
