"""Context sync, host side: a manifest and a content-addressed chunk store for a chosen host directory.

The guest mounts the manifest as a tree of lazy files (see docs/agent-vm/context.md) and asks for chunks by sha256 when a
file is opened; every chunk is verified against the manifest in the guest. This module never writes to the host tree.
"""
import contextlib
import copy
import fnmatch
import hashlib
import base64
import os
import queue
import re
import stat
import tempfile
import threading

from .errors import AgentError, ToolError

FORMAT = 1
CHUNK = 65536                                     # fixed-size chunks in slice 1; the entry's chunk list allows FastCDC later
MAX_FILE = 512 << 20
MAX_ENTRIES = 200000

# Deny by default. Matched case-insensitively: directory names against every directory component, file patterns against the
# base name, path patterns against the path and every tail of it (so a nested repository's .git/config is covered too).
DENY_DIRS = {".ssh", ".gnupg", ".aws", ".azure", ".kube", ".password-store", "keyrings"}
DENY_FILES = [".env", ".env.*", "*.env", "*.pem", "*.key", "*.p12", "*.pfx", "*.jks", "*.keystore", "id_rsa*", "id_dsa*",
              "id_ecdsa*", "id_ed25519*", ".netrc", "_netrc", ".npmrc", ".pypirc", ".git-credentials", "credentials",
              "credentials.*", "secrets", "secrets.*", "*.kdbx", "*.gpg", "*.asc", "token", "*.token", "kubeconfig",
              ".dockercfg", "terraform.tfstate*", "*.tfvars", "login.keychain*", "cookies.sqlite", "logins.json", "key4.db",
              ".pgpass", ".htpasswd", "*.ovpn", "*.ppk", ".boto", ".s3cfg", ".vault-token", "service-account*.json",
              ".envrc", "local.settings.json", ".bash_history", ".zsh_history"]
DENY_PATHS = [".git/config", ".git/config.worktree", ".git/modules/*/config", ".git/modules/*/config.worktree", ".git/worktrees/*/config.worktree",
              ".docker/config.json", ".config/gcloud", ".config/gcloud/*", ".claude/.credentials.json", ".config/gh/hosts.yml", ".m2/settings.xml"]
# A mount may re-admit ordinary patterns with allow=[...] (.env.example). Key material and cloud credentials are never re-admitted:
# a path with any component (or tail) matching these stays withheld whatever allow says.
NEVER_ALLOW = ["*.pem", "*.key", "id_rsa*", "id_dsa*", "id_ecdsa*", "id_ed25519*", "*.p12", "*.pfx", "*.kdbx", "*.ppk", ".ssh", ".gnupg",
               ".git-credentials", ".netrc", "_netrc", "*.jks", "*.keystore", ".aws", ".azure", ".kube", ".password-store", "keyrings",
               "credentials", "credentials.*", "kubeconfig", ".dockercfg", ".pgpass", ".vault-token", "service-account*.json",
               "terraform.tfstate*", "login.keychain*", "key4.db", "logins.json"]
NEVER_ALLOW_PATHS = [".docker/config.json", ".config/gcloud", ".config/gcloud/*", ".claude/.credentials.json", ".config/gh/hosts.yml"]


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


def _path_match(low, pats):
    return any(fnmatch.fnmatchcase(low, p) or fnmatch.fnmatchcase(low, "*/" + p) for p in pats)


def _never(low):
    return any(fnmatch.fnmatchcase(c, n) for c in low.split("/") for n in NEVER_ALLOW) or _path_match(low, NEVER_ALLOW_PATHS)


def denied(rel, is_dir, allow=()):
    """Why a path (relative, '/'-separated) is not shared, or None."""
    low = rel.lower()
    parts = low.split("/")
    base = parts[-1]
    why = None
    for p in parts if is_dir else parts[:-1]:
        if p in DENY_DIRS:
            why = "secret directory " + p
    if why is None and not is_dir:
        for pat in DENY_FILES:
            if fnmatch.fnmatchcase(base, pat):
                why = "secret file pattern " + pat
                break
    if why is None and _path_match(low, DENY_PATHS):
        why = "credential file " + rel
    if why is None and not is_dir and base in DENY_DIRS:
        why = "secret name " + base
    if why is None or _never(low):
        return why
    for a in allow:
        a = a.lower()
        if fnmatch.fnmatchcase(low, a) or fnmatch.fnmatchcase(base, a):
            return None
    return why


def in_git(rel):
    return any(p.lower() == ".git" for p in rel.split("/"))


# Control characters, line separators and the marks that change the direction of text: such a name adds lines to a diff or shows another one.
ODD_CHARS = re.compile("[\0-\x1f\x7f-\x9f\u061c\u200e\u200f\u2028-\u202e\u2066-\u2069]")

# Characters that HFS+ leaves out when it compares names (those that ODD_CHARS does not have). Ordinary in some scripts and in emoji.
HFS_IGNORED = re.compile("[\u200c\u200d\u206a-\u206f\ufeff]")


def odd_name(rel):
    """Why the guest's name for a file is not used on the host, or None."""
    if ODD_CHARS.search(rel):
        return "a control or text direction character in the name"
    if any(p.endswith((".", " ")) or re.fullmatch(r"git~\d+", p.lower()) for p in rel.split("/")):
        return "a name that Windows file systems take for another one (a dot or space at the end, GIT~1)"
    bare = HFS_IGNORED.sub("", rel)
    if bare != rel and (in_git(bare) or denied(bare, False)):
        return "a name that macOS file systems take for another one, which is not written"
    return None


def why_not_written(rel, allow=()):
    """Why bytes from the guest are never written to the host path `rel` (relative to its root), or None."""
    if in_git(rel):
        return "inside a .git directory (hooks and repository state are never written back)"
    why = denied(rel, False, allow)
    return "withheld by the secrets filter (%s)" % why if why else odd_name(rel)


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


HEADER = b"coal-ctx-1\n"
TYPE_CODE = {"dir": "d", "file": "f", "symlink": "l"}


def entry_line(e):
    """One manifest line, the text the guest parses and hashes: type, octal mode, size, mtime (s), path, symlink target, chunk hashes."""
    return "%s\t%o\t%d\t%d\t%s\t%s\t%s\n" % (TYPE_CODE[e["type"]], e["mode"], e["size"] if e["type"] != "symlink" else 0,
                                                 e.get("mtime", 0), e["path"], e.get("target", ""), ",".join(e.get("chunks", [])))


def manifest_text(entries):
    return HEADER + "".join(entry_line(e) for e in entries).encode()


GITCONFIG = "/etc/gitconfig"                      # in the guest; ContextMounts.mount writes it when the directory is a git repository
GITCONFIG_B64 = base64.b64encode(b"[core]\n\tcheckStat = minimal\n\ttrustctime = false\n\tfileMode = true\n[safe]\n\tdirectory = *\n").decode()


def is_git(entries):
    return any(e["path"] == ".git" for e in entries)


def root_id(entries):
    """The attested identity of a tree: sha256 of the header and the manifest lines in path order. The guest hashes the
    bytes it received and must arrive at the same value."""
    return sha256_bytes(manifest_text(entries))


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
            if "\t" in name or "\n" in name or name in (".", ".."):
                skip("name with a tab or newline")
                continue
            try:
                name.encode("utf-8")
            except UnicodeEncodeError:
                skip("name that is not UTF-8")
                continue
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
                entries.append({"path": r, "type": "dir", "mode": stat.S_IMODE(st.st_mode), "size": 0, "mtime": int(st.st_mtime)})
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
                                "size": st.st_size, "mtime": int(st.st_mtime), "chunks": chunks, "sha256": whole})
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
        self.by_path = {e["path"]: e for e in manifest["entries"]}
        self.base = {}                                        # path -> entry (None: deleted) left by write-back applies
        self.allow, self.exclude = (), ()                     # the mount's own patterns, applied again to write-back
        self.served = {}                                      # chunk sha256 -> count (the host's own account of what left)
        os.makedirs(cas_dir, mode=0o700, exist_ok=True)
        with contextlib.suppress(PermissionError):
            os.chmod(cas_dir, 0o700)                          # copies of the files; made 0755 by older gateways

    def for_copy(self):
        """The same mount in a copy of the VM. What an apply changes in the base is the copy's own: the others still hold the old bytes."""
        m = copy.copy(self)
        m.base, m.served = dict(self.base), {}
        return m

    def _cas_path(self, sha):
        return os.path.join(self.cas, sha[:2], sha)

    def store(self, sha, data):
        """Puts a chunk into the cache, which the mounts of all copies and other gateways use at the same time."""
        cp = self._cas_path(sha)
        os.makedirs(os.path.dirname(cp), exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=os.path.dirname(cp))
        try:
            with os.fdopen(fd, "wb") as f:
                f.write(data)
            os.replace(tmp, cp)
        except OSError:
            os.unlink(tmp)
            raise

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
        self.store(sha, data)
        self.served[sha] = self.served.get(sha, 0) + 1
        return data

    def summary(self):
        m = self.manifest
        return {"name": self.name, "root_id": m["root_id"], "entries": len(m["entries"]), "files": sum(e["type"] == "file" for e in m["entries"]),
                "bytes": m["bytes"], "denied": m["denied"], "skipped": m["skipped"]}


def cas_dir():
    return os.path.join(os.path.expanduser(os.environ.get("COAL_CONTEXT_CAS", "~/coal-context")), "cas")


LINES_PER_FRAME = 60000                          # raw bytes of manifest per ctx.add request (base64 grows it by a third)


class ContextMounts:
    """The host side of the mounts of one guest: sends manifests, answers ctx.need events with verified chunks. One worker
    thread answers, so the link's reader never waits for a file read."""

    def __init__(self, client, roots=None, cas=None, mounts=None):
        self.client = client
        self.roots = roots if roots is not None else roots_from_env()
        self.cas = cas or cas_dir()
        self.mounts = mounts or {}
        self.pending = {}                                # mount name -> the diff last shown (write-back applies exactly that)
        self.writebacks = []                             # audit records of applies
        self.audit_path = None                           # a JSON-lines file in the session bundle
        self.q = queue.Queue()
        self.errors = []
        self.fetched_events = 0
        self.hold = None                                 # test hook: an Event the worker waits for before answering
        client.add_listener(self._event)
        threading.Thread(target=self._worker, daemon=True).start()

    def frozen(self):
        """(mounts, records of applies) as they are now, for for_copy() later. Taken while the VM stands still: an apply after that changes the
        base, and a copy with the older files would take them for edits that put the old text back."""
        return {name: m.for_copy() for name, m in list(self.mounts.items())}, list(self.writebacks)

    def for_copy(self, client, frozen):
        """The same mounts for a copy of the VM (coal_fork), which asks on its own link. A diff that was shown stays with the VM it was
        made of."""
        c = ContextMounts(client, self.roots, self.cas, {name: m.for_copy() for name, m in frozen[0].items()})
        c.writebacks = list(frozen[1])
        try:
            client.request("ctx.resend", timeout=30)     # what the VM had asked for when it was copied
        except AgentError:
            pass                                         # an older agentd: an open that was waiting ends with its timeout
        return c

    def _event(self, msg):
        if msg.get("event") == "ctx.need":
            self.q.put(msg)

    def _worker(self):
        while True:
            msg = self.q.get()
            if msg is None:
                return
            sha = str(msg.get("sha"))
            try:
                if self.hold is not None:
                    self.hold.wait()
                m = self.mounts.get(msg.get("mount"))
                if m is None:
                    raise ToolError("the guest asked for a chunk of unknown mount %r" % msg.get("mount"))
                data = m.chunk(sha)
                try:
                    self.client.request("ctx.data", timeout=60, data=base64.b64encode(data).decode())
                except AgentError as e:
                    if "waiting" not in str(e):
                        raise
                    continue                             # it was asked for twice (ctx.resend) and is there: nothing to refuse
                self.fetched_events += 1
            except Exception as e:                       # noqa: BLE001 - tell the guest at once; keep the reason
                self.errors.append(str(e))
                text = str(e)
                why, code = ("changed", 116) if "changed" in text else ("denied", 13) if "allowlist" in text or "no longer lies" in text \
                    else ("unknown", 5) if "not in the manifest" in text or "unknown mount" in text else ("unreadable", 5)
                try:
                    self.client.request("ctx.refuse", timeout=30, path=sha, stream=why, mode=code)
                except Exception as e2:                  # noqa: BLE001 - the guest's own timeout still ends the wait
                    self.errors.append("refusal not delivered: %s" % e2)

    def close(self):
        self.q.put(None)

    def mount(self, path, name, allow=(), exclude=()):
        """Scans `path` (inside an allowlisted root), mounts it as /ctx/<name> in the guest and returns the summary."""
        if name in self.mounts:
            raise ToolError("a mount named %s exists" % name)
        manifest = scan(path, allow, exclude, roots=self.roots)
        mt = Mount(name, allowed_root(path, self.roots), manifest, self.cas)
        mt.allow, mt.exclude = tuple(allow), tuple(exclude)
        try:
            self.client.request("ctx.begin", timeout=30, cmd=name)
        except AgentError as e:
            if e.errno != 17:
                raise
            raise ToolError("the guest has a mount named %s already (after coal_restore it has those of the snapshot, and the host no longer answers "
                            "for them): use another name" % name)
        text = manifest_text(manifest["entries"])[len(HEADER):]
        lines = text.splitlines(keepends=True)
        batch, size = [], 0
        for ln in lines + [None]:
            if ln is None or size + len(ln) > LINES_PER_FRAME:
                if batch:
                    self.client.request("ctx.add", timeout=60, cmd=name, data=base64.b64encode(b"".join(batch)).decode())
                batch, size = [], 0
            if ln is not None:
                batch.append(ln)
                size += len(ln)
        r = self.client.request("ctx.end", timeout=30, cmd=name, path=manifest["root_id"])
        if r.get("root_id") != manifest["root_id"]:
            raise ToolError("the guest computed root %s, the host %s" % (r.get("root_id"), manifest["root_id"]))
        self.mounts[name] = mt
        if is_git(manifest["entries"]):
            # git compares what a stat says with its index; the stubs carry the host's mtime and size, so "minimal" (mtime, size) is
            # what keeps `git status` from opening every file. System-wide in the guest, so the mount's .git/config can stay private.
            self.client.request("fs.write", timeout=30, path=GITCONFIG, data=GITCONFIG_B64, mode=0o644)
        out = mt.summary()
        out["guest_path"] = r.get("root", "/ctx/" + name)
        return out

    def status(self, name):
        r = self.client.request("ctx.status", timeout=30, cmd=name)
        return {k: v for k, v in r.items() if k != "id" and k != "ok"}

    def diff(self, name):
        from . import context_write
        return context_write.diff(self, name)

    def apply(self, name, expected, paths=None, who="gateway", backup=True, executable=()):
        from . import context_write
        return context_write.apply(self, name, expected, paths, who, backup, executable)
