"""Context sync, host side: a manifest and a content-addressed chunk store for a chosen host directory.

The guest mounts the manifest as a tree of lazy files (see docs/agent-vm/context.md) and asks for chunks by sha256 when a
file is opened; every chunk is verified against the manifest in the guest. This module never writes to the host tree.
"""
import fnmatch
import hashlib
import json
import os
import stat
import tempfile

from .errors import ToolError

FORMAT = 1
CHUNK = 65536                                     # fixed-size chunks in slice 1; the entry's chunk list allows FastCDC later
MAX_FILE = 512 << 20
MAX_ENTRIES = 200000

# Deny by default. Matched against every path component (directories) and the base name (files); lower-cased.
DENY_DIRS = {".ssh", ".gnupg", ".aws", ".azure", ".kube", ".password-store", ".config/gcloud", "keyrings"}
DENY_FILES = [".env", ".env.*", "*.env", "*.pem", "*.key", "*.p12", "*.pfx", "*.jks", "*.keystore", "id_rsa*", "id_dsa*",
              "id_ecdsa*", "id_ed25519*", ".netrc", "_netrc", ".npmrc", ".pypirc", ".git-credentials", "credentials",
              "credentials.*", "secrets", "secrets.*", "*.kdbx", "*.gpg", "*.asc", "token", "token.*", "*.token", "kubeconfig",
              ".dockercfg", "terraform.tfstate*", "*.tfvars", "login.keychain*", "cookies.sqlite", "logins.json", "key4.db"]
DENY_PATHS = [".git/config", ".docker/config.json", ".config/gcloud/*"]
# A mount may re-admit ordinary patterns with allow=[...] (.env.example); key material is never re-admitted.
NEVER_ALLOW = ["*.pem", "*.key", "id_rsa*", "id_dsa*", "id_ecdsa*", "id_ed25519*", "*.p12", "*.pfx", "*.kdbx", ".ssh", ".gnupg",
               ".git-credentials", ".netrc", "*.jks", "*.keystore"]


def sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def roots_from_env():
    return [r for r in os.environ.get("COAL_CONTEXT_ROOTS", "").split(os.pathsep) if r]


def allowed_root(path, roots):
    """The real path of `path` when it lies inside one of the allowlisted roots, else a ToolError."""
    if not roots:
        raise ToolError("no context root is allowlisted: set COAL_CONTEXT_ROOTS (path list) on the gateway host")
    real = os.path.realpath(path)
    for r in roots:
        rr = os.path.realpath(r)
        if real == rr or real.startswith(rr + os.sep):
            if not os.path.isdir(real):
                raise ToolError("%s is not a directory" % path)
            return real
    raise ToolError("%s is not inside an allowlisted context root" % path)


def denied(rel, is_dir, allow=()):
    """Why a path (relative, '/'-separated) is not shared, or None."""
    parts = rel.lower().split("/")
    base = parts[-1]
    why = None
    for p in parts[:-1] if not is_dir else parts:
        if p in DENY_DIRS:
            why = "secret directory " + p
    if why is None and not is_dir:
        for pat in DENY_FILES:
            if fnmatch.fnmatchcase(base, pat):
                why = "secret file pattern " + pat
                break
    if why is None and any(fnmatch.fnmatchcase(rel.lower(), p) for p in DENY_PATHS):
        why = "credential file " + rel
    if why is None and not is_dir and base in DENY_DIRS:
        why = "secret name " + base
    if why is None:
        return None
    for a in allow:
        if fnmatch.fnmatchcase(rel, a) or fnmatch.fnmatchcase(base, a):
            if not any(fnmatch.fnmatchcase(base, n) for n in NEVER_ALLOW):
                return None
    return why


def _file_chunks(path):
    chunks, whole = [], hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            b = f.read(CHUNK)
            if not b:
                break
            chunks.append(sha256_bytes(b))
            whole.update(b)
    return chunks, whole.hexdigest()


def root_id(entries):
    """The attested identity of a tree: sha256 of the canonical JSON of its sorted entries."""
    blob = json.dumps([FORMAT, entries], sort_keys=True, separators=(",", ":")).encode()
    return sha256_bytes(blob)


def scan(root, allow=(), exclude=(), roots=None):
    """Walks `root` (never following a symlink out of it) and returns a manifest:
    {"format", "entries": [...], "root_id", "denied": n, "skipped": {reason: n}, "bytes": total file bytes}.
    Entries are sorted by path; a directory entry comes before its content. No file data is read except to hash it."""
    real = allowed_root(root, roots if roots is not None else [root])
    entries, skipped, ndenied, total = [], {}, 0, 0

    def skip(why):
        skipped[why] = skipped.get(why, 0) + 1

    def walk(dirpath, rel):
        nonlocal ndenied, total
        try:
            names = sorted(os.listdir(dirpath))
        except OSError:
            skip("unreadable directory")
            return
        for name in names:
            r = (rel + "/" + name) if rel else name
            p = os.path.join(dirpath, name)
            try:
                st = os.lstat(p)
            except OSError:
                skip("vanished")
                continue
            is_dir = stat.S_ISDIR(st.st_mode)
            if any(fnmatch.fnmatchcase(r, x) or fnmatch.fnmatchcase(name, x) for x in exclude):
                skip("excluded")
                continue
            why = denied(r, is_dir, allow)
            if why:
                ndenied += 1
                continue
            if len(entries) >= MAX_ENTRIES:
                skip("entry limit")
                return
            if stat.S_ISLNK(st.st_mode):
                target = os.readlink(p)
                tr = os.path.realpath(p)
                if os.path.isabs(target) or not (tr == real or tr.startswith(real + os.sep)):
                    skip("symlink leaving the root")
                    continue
                entries.append({"path": r, "type": "symlink", "target": target, "mode": 0o777, "size": len(target)})
            elif is_dir:
                entries.append({"path": r, "type": "dir", "mode": stat.S_IMODE(st.st_mode), "size": 0})
                walk(p, r)
            elif stat.S_ISREG(st.st_mode):
                if st.st_size > MAX_FILE:
                    skip("file over %d MiB" % (MAX_FILE >> 20))
                    continue
                try:
                    chunks, whole = _file_chunks(p)
                except OSError:
                    skip("unreadable file")
                    continue
                total += st.st_size
                entries.append({"path": r, "type": "file", "mode": 0o755 if st.st_mode & 0o111 else 0o644,
                                "size": st.st_size, "chunks": chunks, "sha256": whole})
            else:
                skip("special file")

    walk(real, "")
    entries.sort(key=lambda e: e["path"])
    return {"format": FORMAT, "entries": entries, "root_id": root_id(entries), "denied": ndenied, "skipped": skipped, "bytes": total}


class Mount:
    """A scanned directory served chunk by chunk, with a CAS directory as cache. Nothing here writes outside the CAS."""

    def __init__(self, name, root, manifest, cas_dir):
        self.name, self.root, self.manifest, self.cas = name, root, manifest, cas_dir
        self.index = {}                                       # chunk sha256 -> (entry, chunk number)
        for e in manifest["entries"]:
            for n, c in enumerate(e.get("chunks", [])):
                self.index.setdefault(c, (e, n))
        self.served = {}                                      # chunk sha256 -> count (the host's own account of what left)
        os.makedirs(cas_dir, exist_ok=True)

    def _cas_path(self, sha):
        return os.path.join(self.cas, sha[:2], sha)

    def chunk(self, sha):
        """The bytes of a chunk named in the manifest, verified; ToolError for anything else or for a file that changed."""
        if sha not in self.index:
            raise ToolError("chunk %s is not in the manifest of %s" % (sha[:12], self.name))
        cp = self._cas_path(sha)
        try:
            with open(cp, "rb") as f:
                data = f.read()
            if sha256_bytes(data) == sha:
                self.served[sha] = self.served.get(sha, 0) + 1
                return data
        except OSError:
            pass
        e, n = self.index[sha]
        p = os.path.join(self.root, e["path"])
        d = os.path.dirname(p)
        if os.path.realpath(d) != d and not os.path.realpath(d).startswith(self.root + os.sep) and os.path.realpath(d) != self.root:
            raise ToolError("%s no longer lies inside the context root" % e["path"])
        try:
            fd = os.open(p, os.O_RDONLY | os.O_NOFOLLOW)
        except OSError as ex:
            raise ToolError("%s cannot be read now: %s" % (e["path"], ex.strerror))
        with os.fdopen(fd, "rb") as f:
            if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
                raise ToolError("%s is not a regular file now" % e["path"])
            f.seek(n * CHUNK)
            data = f.read(CHUNK)
        if sha256_bytes(data) != sha:
            raise ToolError("%s changed on the host since the mount (chunk %d); re-mount to see the new state" % (e["path"], n))
        os.makedirs(os.path.dirname(cp), exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(cp))
        with os.fdopen(fd, "wb") as f:
            f.write(data)
        os.replace(tmp, cp)
        self.served[sha] = self.served.get(sha, 0) + 1
        return data

    def summary(self):
        m = self.manifest
        return {"name": self.name, "root_id": m["root_id"], "entries": len(m["entries"]), "files": sum(e["type"] == "file" for e in m["entries"]),
                "bytes": m["bytes"], "denied": m["denied"], "skipped": m["skipped"]}


def cas_dir():
    return os.path.join(os.path.expanduser(os.environ.get("COAL_CONTEXT_CAS", "~/coal-context")), "cas")
