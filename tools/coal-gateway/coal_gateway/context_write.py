"""Context sync, write-back: an explicit, reviewed step from the guest's edits to the host tree.

    diff(mounts, name)  -> what the guest changed under /ctx/<name>, as a unified diff with a sha256 and a list of paths
    apply(mounts, name, expected_diff_sha256, paths=None, who=...)  -> writes exactly that diff to the host, or refuses

Nothing is written implicitly. The diff is computed on the host from what the guest holds (fs.list / fs.hash / fs.read) against the manifest
the mount was made with, by content: a lazy stub nobody opened (size, no blocks) is unchanged by construction; every other file is compared by
the chunk hashes agentd computes (cached there by inode, size, mtime and ctime), and only files whose hashes differ are read. apply() writes the stored bytes of the diff the caller
reviewed (its sha256 must be quoted), never what the guest holds by then, and only when the host file still has the hash it was
mounted with.

Every refusal is a ToolError that names the path and the reason; all selected paths are checked before the first write, so a refusal
leaves the host tree untouched. Each file is written atomically (temp file in the same directory, fsync, rename). The host side checks:
  - the path stays inside the mount root: no "..", no absolute path, no symlink anywhere on the way (O_NOFOLLOW per component);
  - the name has no control characters and is no alias of another one on Windows file systems (odd_name);
  - the path is not withheld by the secrets filter or excluded by the mount, new files included (a guest-created .env stays in the guest);
  - modified or deleted: the host file is a regular file whose chunk hashes are still those of the manifest ("changed on host");
  - added: nothing exists at that path on the host.
"""
import errno
import hashlib
import json
import os
import stat
import threading
import time
import fnmatch

from .context import CHUNK, in_git, odd_name, sha256_bytes, why_not_written
from .errors import ToolError
from .frames import data_of, read_fields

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


def _guest_chunks(client, path):
    """The chunk hashes of a guest file as agentd computes them (fs.hash, cached there by inode, size, mtime and ctime)."""
    out, offset = [], 0
    while True:
        r = client.request("fs.hash", timeout=120, path=path, offset=offset)
        out += r.get("chunks", [])
        offset += len(r.get("chunks", []))
        if not r.get("more") or not r.get("chunks"):
            return out


def _materialised(g):
    """A lazy stub that was never opened has a size and no blocks: it holds the manifest's bytes by construction. Anything the guest wrote
    or read has data (a file that was truncated is empty and differs by size)."""
    return g.get("size", 0) == 0 or g.get("blocks", 1) > 0


def _read_guest(client, path, size_hint):
    data = bytearray()
    offset = 0
    while True:
        r = client.request("fs.read", timeout=60, path=path, offset=offset, limit=READ_CHUNK, **read_fields(client))
        b = data_of(r)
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
        import difflib                                   # only for a diff: ~1 MiB of a gateway process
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
    git_skipped = False
    for rel in sorted(guest):
        g = guest[rel]
        t = g.get("type")
        b = base_entry(m, rel)
        if in_git(rel):                                        # repository state stays in the guest (see _check_path)
            git_skipped = True
            continue
        if odd_name(rel):
            unsupported.append("%r: %s" % (rel, odd_name(rel)))
            continue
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
        if b is not None and rel not in m.base and g.get("size") == b["size"] and not _materialised(g):
            continue                                            # a stub nobody opened: unchanged by construction, nothing to read
        if b is not None and g.get("size") == b["size"] and _guest_chunks(client, "/ctx/%s/%s" % (name, rel)) == b.get("chunks", []):
            continue                                            # decided by content (agentd's chunk hashes), not by mtime
        data = _read_guest(client, "/ctx/%s/%s" % (name, rel), g.get("size", 0))
        total += len(data)
        if total > MAX_DIFF_BYTES:
            raise ToolError("the guest's changes exceed %d MiB; apply them in parts or copy files out another way" % (MAX_DIFF_BYTES >> 20))
        if b is not None and _chunks(data) == b.get("chunks", []):
            continue                                            # the file changed between the hash and the read, back to the base
        changes[rel] = {"status": "added" if b is None else "modified", "data": data, "mode": g.get("mode", 0o644) & 0o777,
                        "old": None if b is None else _base_content(m, b)}
    for rel, e in sorted(m.by_path.items()):
        if e["type"] != "file" or rel in changes or in_git(rel) or odd_name(rel):
            continue
        b = base_entry(m, rel)
        if b is not None and b["type"] == "file" and rel not in guest:
            changes[rel] = {"status": "deleted", "data": None, "mode": 0, "old": _base_content(m, b)}
    if git_skipped:
        unsupported.append(".git: repository state is never written back (commit in the guest and fetch, or copy files out)")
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
                "base_sha256": None if c["old"] is None else sha256_bytes(c["old"]),
                "executable": bool(c["status"] == "added" and c["mode"] & 0o111)} for rel, c in sorted(changes.items())]
    return {"diff": body, "diff_sha256": sha, "changes": listing, "unsupported": unsupported}


# ---- apply ----------------------------------------------------------------------------------------------------------------

def _refuse(rel, why):
    raise ToolError("refused %s: %s" % (rel, why))


def _check_path(m, rel):
    parts = rel.split("/")
    if not rel or rel.startswith("/") or "\0" in rel or any(p in ("", ".", "..") for p in parts):
        _refuse(rel, "not a path inside the mount root")
    why = why_not_written(rel, m.allow)
    if why:
        _refuse(rel, why)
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


def _ident(st):
    return {"dev": st.st_dev, "ino": st.st_ino, "size": st.st_size, "mtime_ns": st.st_mtime_ns, "ctime_ns": st.st_ctime_ns}


def _same(a, b, ctime=True):
    keys = ("dev", "ino", "size", "mtime_ns") + (("ctime_ns",) if ctime else ())
    return all(a[k] == b[k] for k in keys)


def _backup_name(dfd, fname):
    for n in range(1000):
        cand = fname + ".coal-orig" + ("" if n == 0 else ".%d" % n)
        try:
            os.stat(cand, dir_fd=dfd, follow_symlinks=False)
        except FileNotFoundError:
            return cand
    raise ToolError("too many backups of %s" % fname)


def _write_tmp(dfd, fname, data, mode):
    tmp = ".%s.coal-%d.tmp" % (fname, os.getpid())
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, mode, dir_fd=dfd)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.chmod(tmp, mode, dir_fd=dfd)
    except BaseException:
        try:
            os.unlink(tmp, dir_fd=dfd)
        except OSError:
            pass
        raise
    return tmp


def _new_mode(c, executable):
    """The mode of an added file: 0644, or 0755 when the guest made it executable and the caller allowed that path."""
    return 0o755 if executable and c["mode"] & 0o111 else 0o644


def _apply_one(m, rel, c, backup, executable=False):
    """Writes one file. Returns {"path", "status", and for replaced files "replaced": identity of the host file that was there,
    "replaced_sha256", "backup"}. The original stays open from the hash check to the end: its identity (device, inode, size, mtime,
    ctime) must still be what the path shows right before the change. There is no portable compare-and-rename, so a writer that
    replaces the file inside the last window (between that check and the rename) is overwritten; with backup the replaced file is kept
    as a hard link made before the change, so what was there at the link is never lost."""
    parts = rel.split("/")
    status = c["status"]
    dfd, fname = _open_parent(m, rel, parts, create=status == "added")
    out = {"path": rel, "status": status}
    ofd = None
    tmp = bname = None
    try:
        if status != "deleted":                                         # first: nothing may fail once the host file is written
            chunks = _chunks(c["data"])
            for i, h in enumerate(chunks):
                if not os.path.exists(m._cas_path(h)):
                    m.store(h, c["data"][i * CHUNK:(i + 1) * CHUNK])
        if status == "added":
            tmp = _write_tmp(dfd, fname, c["data"], _new_mode(c, executable))
            try:
                os.link(tmp, fname, src_dir_fd=dfd, dst_dir_fd=dfd, follow_symlinks=False)     # exclusive: fails if anything appeared
            except FileExistsError:
                _refuse(rel, "exists on host")
            os.unlink(tmp, dir_fd=dfd)
            tmp = None
            base_mode = _new_mode(c, executable)
        else:
            try:
                ofd = os.open(fname, os.O_RDONLY | os.O_NOFOLLOW, dir_fd=dfd)
            except OSError as e:
                _refuse(rel, "changed on host (%s)" % e.strerror)
            st0 = os.fstat(ofd)
            if not stat.S_ISREG(st0.st_mode):
                _refuse(rel, "not a regular file on the host")
            with os.fdopen(os.dup(ofd), "rb") as f:
                orig = f.read()
            b = base_entry(m, rel)
            if b is None or b["type"] != "file" or _chunks(orig) != b.get("chunks", []):
                _refuse(rel, "changed on host since it was mounted")
            ident0 = _ident(st0)
            base_mode = st0.st_mode & 0o777
            if status == "modified":
                tmp = _write_tmp(dfd, fname, c["data"], base_mode)
            if not _same(_ident(os.stat(fname, dir_fd=dfd, follow_symlinks=False)), ident0):
                _refuse(rel, "changed on host while it was being applied")
            if backup:
                bname = _backup_name(dfd, fname)
                os.link(fname, bname, src_dir_fd=dfd, dst_dir_fd=dfd, follow_symlinks=False)
                if not _same(_ident(os.stat(bname, dir_fd=dfd, follow_symlinks=False)), ident0, ctime=False):
                    os.unlink(bname, dir_fd=dfd)                                              # linked something else: not ours to keep
                    bname = None
                    _refuse(rel, "changed on host while it was being applied")
            if status == "modified":
                os.replace(tmp, fname, src_dir_fd=dfd, dst_dir_fd=dfd)
                tmp = None
            else:
                os.unlink(fname, dir_fd=dfd)
            out["replaced"] = ident0
            out["replaced_sha256"] = sha256_bytes(orig)
            out["backup"] = bname
        if status == "deleted":
            m.base[rel] = None
        else:
            for i, h in enumerate(chunks):                              # the applied bytes become the mount's base: a later diff is against them
                m.index.setdefault(h, ({"path": rel}, i))
            m.base[rel] = {"type": "file", "mode": base_mode, "size": len(c["data"]), "mtime": int(time.time()), "path": rel, "chunks": chunks}
            out["sha256"] = sha256_bytes(c["data"])
        return out
    finally:
        if tmp is not None:
            try:
                os.unlink(tmp, dir_fd=dfd)
            except OSError:
                pass
        if ofd is not None:
            os.close(ofd)
        if dfd is not None:
            os.close(dfd)


_applying = threading.Lock()                       # copies of a VM (coal_fork) have mounts of the same host directory


def apply(mounts, name, expected, paths=None, who="gateway", backup=True, executable=()):
    """`executable`: added paths that may keep the guest's executable bit; every other added file is written 0644. One apply at a time:
    the check of a host file and the change belong together."""
    with _applying:
        return _apply(mounts, name, expected, paths, who, backup, executable)


def _apply(mounts, name, expected, paths, who, backup, executable):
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
    executable = set(executable or ())
    for rel in executable:
        if rel not in sel:
            _refuse(rel, "named as executable but not applied")
    for rel in sel:
        _validate(m, rel, pend["changes"][rel])
    done, failure = [], None
    for rel in sel:
        try:
            done.append(_apply_one(m, rel, pend["changes"][rel], backup, rel in executable))
        except (ToolError, OSError) as e:                               # a race lost or a full disk after the first file: say what was written
            failure = str(e)
            break
    rec = {"time": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()), "who": who, "mount": name, "root_id": m.manifest["root_id"],
           "diff_sha256": pend["sha256"], "backup": bool(backup), "applied": done}
    if failure:
        rec["stopped"] = failure
    mounts.writebacks.append(rec)
    if mounts.audit_path:
        with open(mounts.audit_path, "a") as f:
            f.write(json.dumps(rec, sort_keys=True) + "\n")
    for r in done:
        pend["changes"].pop(r["path"], None)
    if failure:
        raise ToolError("%s; applied before that: %s" % (failure, ", ".join(r["path"] for r in done) or "nothing"))
    return rec
