"""Context sync, write-back: an explicit, reviewed step from the guest's edits to the host tree.

    diff(mounts, name)  -> what the guest changed under /ctx/<name>, as a unified diff with a sha256 and a list of paths
    apply(mounts, name, expected_diff_sha256, paths=None, who=...)  -> writes exactly that diff to the host, or refuses

Nothing is written implicitly. The diff is computed on the host from what the guest holds (fs.list / fs.read) against the manifest the
mount was made with: a file is looked at only when its size or mtime differ from the manifest (an edit that keeps both is not seen),
and a changed file is compared by chunk hash, so untouched files cost nothing. apply() writes the stored bytes of the diff the caller
reviewed (its sha256 must be quoted), never what the guest holds by then, and only when the host file still has the hash it was
mounted with.

Every refusal is a ToolError that names the path and the reason; all selected paths are checked before the first write, so a refusal
leaves the host tree untouched. Each file is written atomically (temp file in the same directory, fsync, rename). The host side checks:
  - the path stays inside the mount root: no "..", no absolute path, no symlink anywhere on the way (O_NOFOLLOW per component);
  - the path is not withheld by the secrets filter or excluded by the mount, new files included (a guest-created .env stays in the guest);
  - modified or deleted: the host file is a regular file whose chunk hashes are still those of the manifest ("changed on host");
  - added: nothing exists at that path on the host.
"""
import base64
import difflib
import errno
import hashlib
import json
import os
import stat
import time
import fnmatch

from .context import CHUNK, denied, sha256_bytes
from .errors import ToolError

MAX_DIFF_BYTES = 64 << 20
READ_CHUNK = 96 * 1024


def _list_guest(client, root):
    """{relative path: entry} of everything below `root` in the guest (fs.list, paged)."""
    out = {}
    stack = [("", root)]
    while stack:
        rel, path = stack.pop()
        offset = 0
        while True:
            r = client.request("fs.list", timeout=60, path=path, offset=offset)
            ents = r.get("entries", [])
            for e in ents:
                name = e["name"]
                p = rel + "/" + name if rel else name
                out[p] = e
                if e.get("type") == "dir":
                    stack.append((p, path + "/" + name))
            offset += len(ents)
            if not r.get("truncated") or not ents:
                break
    return out


def _read_guest(client, path, size_hint):
    data = bytearray()
    offset = 0
    while True:
        r = client.request("fs.read", timeout=60, path=path, offset=offset, limit=READ_CHUNK)
        b = base64.b64decode(r.get("data", ""))
        data += b
        offset += len(b)
        if r.get("eof") or not b:
            return bytes(data)
        if len(data) > MAX_DIFF_BYTES:
            raise ToolError("%s is larger than the %d MiB a diff may carry" % (path, MAX_DIFF_BYTES >> 20))


def _chunks(data):
    return [sha256_bytes(data[i:i + CHUNK]) for i in range(0, len(data), CHUNK)]


def _is_text(b):
    if b"\0" in b:
        return False
    try:
        b.decode("utf-8")
        return True
    except UnicodeDecodeError:
        return False


def _unified(rel, old, new):
    if old is not None and new is not None and old == new:
        return ""
    if (old is None or _is_text(old)) and (new is None or _is_text(new)):
        a = [] if old is None else old.decode().splitlines(keepends=True)
        b = [] if new is None else new.decode().splitlines(keepends=True)
        lines = list(difflib.unified_diff(a, b, "/dev/null" if old is None else "a/" + rel, "/dev/null" if new is None else "b/" + rel))
        out = []
        for ln in lines:
            out.append(ln if ln.endswith("\n") else ln + "\n\\ No newline at end of file\n")
        return "".join(out)
    return "Binary files %s and %s differ (sha256 %s -> %s)\n" % (
        "/dev/null" if old is None else "a/" + rel, "/dev/null" if new is None else "b/" + rel,
        "-" if old is None else sha256_bytes(old), "-" if new is None else sha256_bytes(new))


def base_entry(m, rel):
    """The entry the host is expected to match: the manifest's, or what an earlier apply left there."""
    if rel in m.base:
        return m.base[rel]
    return m.by_path.get(rel)


def _base_content(m, e):
    return b"".join(m.chunk(c) for c in e.get("chunks", []))


def diff(mounts, name):
    m = mounts.mounts.get(name)
    if m is None:
        raise ToolError("no context mount named %s" % name)
    client = mounts.client
    guest = _list_guest(client, "/ctx/" + name)
    changes, unsupported, total = {}, [], 0
    for rel in sorted(guest):
        g = guest[rel]
        t = g.get("type")
        b = base_entry(m, rel)
        if t == "dir":
            if b is not None and b["type"] != "dir":
                unsupported.append("%s: a directory where the mount has a %s" % (rel, b["type"]))
            continue
        if t != "file":
            if b is None or b["type"] != "symlink" or t != "symlink":
                unsupported.append("%s: a %s (only regular files are written back)" % (rel, t))
            continue
        if b is not None and b["type"] != "file":
            unsupported.append("%s: a file where the mount has a %s" % (rel, b["type"]))
            continue
        if b is not None and rel not in m.base and g.get("size") == b["size"] and g.get("mtime") == b["mtime"]:
            continue                                            # untouched: the stub still carries the manifest's size and mtime
        data = _read_guest(client, "/ctx/%s/%s" % (name, rel), g.get("size", 0))
        total += len(data)
        if total > MAX_DIFF_BYTES:
            raise ToolError("the guest's changes exceed %d MiB; apply them in parts or copy files out another way" % (MAX_DIFF_BYTES >> 20))
        if b is not None and _chunks(data) == b.get("chunks", []):
            continue                                            # written but identical
        changes[rel] = {"status": "added" if b is None else "modified", "data": data, "mode": g.get("mode", 0o644) & 0o777,
                        "old": None if b is None else _base_content(m, b)}
    for rel, e in sorted(m.by_path.items()):
        if e["type"] != "file" or rel in changes:
            continue
        b = base_entry(m, rel)
        if b is not None and b["type"] == "file" and rel not in guest:
            changes[rel] = {"status": "deleted", "data": None, "mode": 0, "old": _base_content(m, b)}
    text = []
    for rel in sorted(changes):
        c = changes[rel]
        text.append("diff --coal a/%s b/%s\n%s" % (rel, rel, "" if c["status"] == "modified" else
                                                      "%s file\n" % ("new" if c["status"] == "added" else "deleted")))
        text.append(_unified(rel, c["old"], c["data"]))
    body = "".join(text)
    sha = sha256_bytes(body.encode())
    mounts.pending[name] = {"sha256": sha, "changes": changes, "text": body}
    listing = [{"path": rel, "status": c["status"], "bytes": 0 if c["data"] is None else len(c["data"]),
                "sha256": None if c["data"] is None else sha256_bytes(c["data"]),
                "base_sha256": None if c["old"] is None else sha256_bytes(c["old"])} for rel, c in sorted(changes.items())]
    return {"diff": body, "diff_sha256": sha, "changes": listing, "unsupported": unsupported}


# ---- apply ----------------------------------------------------------------------------------------------------------------

def _refuse(rel, why):
    raise ToolError("refused %s: %s" % (rel, why))


def _check_path(m, rel):
    parts = rel.split("/")
    if not rel or rel.startswith("/") or "\0" in rel or any(p in ("", ".", "..") for p in parts):
        _refuse(rel, "not a path inside the mount root")
    why = denied(rel, False, m.allow)
    if why:
        _refuse(rel, "withheld by the secrets filter (%s)" % why)
    if any(fnmatch.fnmatchcase(p, pat) or fnmatch.fnmatchcase(rel, pat) for pat in m.exclude for p in parts):
        _refuse(rel, "excluded from this mount")
    return parts


def _open_parent(m, rel, parts, create):
    """A descriptor of the directory that holds `rel`, walked component by component without following a symlink. With create=False a
    missing directory returns (None, name); with create=True it is made (only below the root)."""
    fd = os.open(m.root, os.O_RDONLY | os.O_DIRECTORY)
    try:
        for p in parts[:-1]:
            try:
                nfd = os.open(p, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
            except FileNotFoundError:
                if not create:
                    os.close(fd)
                    return None, parts[-1]
                os.mkdir(p, 0o755, dir_fd=fd)
                nfd = os.open(p, os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW, dir_fd=fd)
            except OSError as e:
                _refuse(rel, "%s is a symlink or not a directory on the host (%s)" % (p, e.strerror))
            os.close(fd)
            fd = nfd
    except BaseException:
        try:
            os.close(fd)
        except OSError:
            pass
        raise
    return fd, parts[-1]


def _host_bytes(dfd, name, rel):
    """The host file's bytes, or None if there is none; refuses a symlink or a non-regular file."""
    try:
        st = os.stat(name, dir_fd=dfd, follow_symlinks=False)
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(st.st_mode):
        _refuse(rel, "not a regular file on the host")
    fd = os.open(name, os.O_RDONLY | os.O_NOFOLLOW, dir_fd=dfd)
    with os.fdopen(fd, "rb") as f:
        return f.read()


def _validate(m, rel, c):
    parts = _check_path(m, rel)
    dfd, name = _open_parent(m, rel, parts, create=False)
    try:
        cur = None if dfd is None else _host_bytes(dfd, name, rel)
    finally:
        if dfd is not None:
            os.close(dfd)
    b = base_entry(m, rel)
    if c["status"] == "added":
        if cur is not None:
            _refuse(rel, "exists on host")
        if b is not None and b["type"] == "file" and rel not in m.base:
            _refuse(rel, "exists in the mount but the host has no such file now: changed on host")
        return
    if cur is None:
        _refuse(rel, "changed on host (the file is gone)")
    if b is None or b["type"] != "file" or _chunks(cur) != b.get("chunks", []):
        _refuse(rel, "changed on host since it was mounted")


def apply(mounts, name, expected, paths=None, who="gateway"):
    m = mounts.mounts.get(name)
    if m is None:
        raise ToolError("no context mount named %s" % name)
    pend = mounts.pending.get(name)
    if pend is None:
        raise ToolError("no diff of %s to apply: call coal_context_diff first and review it" % name)
    if expected != pend["sha256"]:
        raise ToolError("expected_diff_sha256 %s is not the diff of %s that was shown (%s); diff again and review it" % (str(expected)[:16], name, pend["sha256"][:16]))
    sel = sorted(pend["changes"]) if not paths else list(dict.fromkeys(paths))
    for rel in sel:
        if rel not in pend["changes"]:
            _refuse(rel, "not in the diff")
    for rel in sel:
        _validate(m, rel, pend["changes"][rel])
    done = []
    for rel in sel:
        c = pend["changes"][rel]
        parts = rel.split("/")
        dfd, fname = _open_parent(m, rel, parts, create=c["status"] == "added")
        try:
            _validate(m, rel, c)                                    # again, with the directory descriptor in hand
            if c["status"] == "deleted":
                os.unlink(fname, dir_fd=dfd)
                m.base[rel] = None
            else:
                b = base_entry(m, rel)
                try:                                                    # the host file's own mode (the manifest rounds it to 644/755)
                    mode = os.stat(fname, dir_fd=dfd, follow_symlinks=False).st_mode & 0o777
                except FileNotFoundError:
                    mode = c["mode"] & 0o755 or 0o644
                tmp = ".%s.coal-%d.tmp" % (fname, os.getpid())
                fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, mode, dir_fd=dfd)
                try:
                    with os.fdopen(fd, "wb") as f:
                        f.write(c["data"])
                        f.flush()
                        os.fsync(f.fileno())
                    os.chmod(tmp, mode, dir_fd=dfd)
                    os.replace(tmp, fname, src_dir_fd=dfd, dst_dir_fd=dfd)
                except BaseException:
                    try:
                        os.unlink(tmp, dir_fd=dfd)
                    except OSError:
                        pass
                    raise
                chunks = _chunks(c["data"])
                for i, h in enumerate(chunks):                          # the applied bytes become the mount's base: a later diff is against them
                    cp = m._cas_path(h)
                    if not os.path.exists(cp):
                        os.makedirs(os.path.dirname(cp), exist_ok=True)
                        with open(cp + ".tmp", "wb") as f:
                            f.write(c["data"][i * CHUNK:(i + 1) * CHUNK])
                        os.replace(cp + ".tmp", cp)
                    m.index.setdefault(h, ({"path": rel}, i))
                m.base[rel] = {"type": "file", "mode": mode, "size": len(c["data"]), "mtime": int(time.time()), "path": rel, "chunks": chunks}
            done.append(rel)
        finally:
            if dfd is not None:
                os.close(dfd)
    rec = {"time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "who": who, "mount": name, "root_id": m.manifest["root_id"],
           "diff_sha256": pend["sha256"], "applied": [{"path": r, "status": pend["changes"][r]["status"]} for r in done]}
    mounts.writebacks.append(rec)
    if mounts.audit_path:
        with open(mounts.audit_path, "a") as f:
            f.write(json.dumps(rec, sort_keys=True) + "\n")
    for rel in done:
        pend["changes"].pop(rel, None)
    return rec
