"""What the host API may touch on the host: files under the allowlisted roots that the secrets filter does not withhold, and
URLs on public addresses unless the operator opened the network (COAL_NET=open).

    host_roots()                      -> the roots for reading: $COAL_HOST_ROOTS, else $COAL_CONTEXT_ROOTS
    read_host_file(path)              -> bytes of a host file (coal_write_file host_path)
    host_output(path, overwrite)      -> a context manager: a binary file object for writing (coal_read_file save_to)
    fetch(url, timeout, limit)        -> bytes of a URL (coal_download)
"""
import contextlib
import os
import socket
import stat
from types import SimpleNamespace

from .context import denied, why_not_written
from .context_write import _open_parent
from .errors import ToolError


def host_roots(writing=False):
    """A directory that may be mounted (COAL_CONTEXT_ROOTS) may also be read here; only COAL_HOST_ROOTS lets the guest's bytes in."""
    raw = os.environ.get("COAL_HOST_ROOTS")
    if raw is None and not writing:
        raw = os.environ.get("COAL_CONTEXT_ROOTS")
    return [os.path.realpath(r) for r in (raw or "").split(os.pathsep) if r]


def _inside(path, writing=False):
    """(root, path relative to it) for the real path of `path` (its directory for a file that does not exist yet)."""
    roots = host_roots(writing)
    if not roots and writing:
        raise ToolError("save_to is off: set COAL_HOST_ROOTS (path list) on the gateway host to the directories it may write to "
                        "(COAL_CONTEXT_ROOTS does not allow that). Changes in a mounted directory come back with coal_context_diff "
                        "and coal_context_apply")
    if not roots:
        raise ToolError("host file transfer is off: set COAL_HOST_ROOTS (path list) on the gateway host to the directories it may use")
    real = os.path.realpath(path)
    for r in roots:
        if real.startswith(r + os.sep):
            return r, os.path.relpath(real, r).replace(os.sep, "/")
    raise ToolError("%s is not inside an allowed host root (COAL_HOST_ROOTS)" % path)


def _check(path):
    root, rel = _inside(path)
    why = denied(rel, False)
    if why:
        raise ToolError("%s is withheld by the secrets filter (%s)" % (path, why))
    return root, rel


def read_host_file(path):
    _check(path)
    try:
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW)
    except OSError as e:
        raise ToolError("cannot read host file: %s" % e)
    with os.fdopen(fd, "rb") as f:
        if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
            raise ToolError("%s is not a regular file" % path)
        return f.read()


def _existing(path, overwrite):
    """The permissions of the file that save_to would replace, or None; refuses what it must not replace."""
    try:
        st = os.lstat(path)
    except FileNotFoundError:
        return None
    if not stat.S_ISREG(st.st_mode):
        raise ToolError("%s is not a regular file" % path)
    if not overwrite:
        raise ToolError("%s exists: pass overwrite=true to replace it, or choose another name" % path)
    return st.st_mode & 0o777


@contextlib.contextmanager
def host_output(path, overwrite=False):
    """The file appears (or is replaced) when the block ends without an error; until then the bytes are in a temporary file beside it."""
    root, rel = _inside(path, writing=True)
    why = why_not_written(rel)
    if why:
        raise ToolError("%s: %s" % (path, why))
    mode = _existing(path, overwrite)
    tmp, dfd = ".coal-%d-%s.tmp" % (os.getpid(), os.urandom(4).hex()), None
    try:
        # the directory that was checked: one swapped for a link since then is refused, and everything below goes through it
        dfd, name = _open_parent(SimpleNamespace(root=root), rel, rel.split("/"), create=False)
        if dfd is None:
            raise ToolError("cannot write host file: the directory of %s does not exist" % path)
        fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o644, dir_fd=dfd)
        try:
            with os.fdopen(fd, "wb") as f:
                if mode is not None:
                    os.fchmod(fd, mode)
                yield f
            if mode is None:
                os.close(os.open(name, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o644, dir_fd=dfd))       # fails if anything appeared meanwhile
            os.replace(tmp, name, src_dir_fd=dfd, dst_dir_fd=dfd)
        finally:
            with contextlib.suppress(FileNotFoundError):
                os.unlink(tmp, dir_fd=dfd)
    except OSError as e:
        raise ToolError("cannot write host file: %s" % e)
    finally:
        if dfd is not None:
            os.close(dfd)


# ---- downloads --------------------------------------------------------------------------------------------------------

def network_open():
    return os.environ.get("COAL_NET") == "open"


def _public(addr):
    import ipaddress
    ip = ipaddress.ip_address(addr.split("%", 1)[0])
    if isinstance(ip, ipaddress.IPv6Address) and ip.ipv4_mapped:
        ip = ip.ipv4_mapped
    return ip.is_global


def _check_name(host, port):
    try:
        infos = socket.getaddrinfo(host, port, type=socket.SOCK_STREAM)
    except OSError as e:
        raise ToolError("download failed: %s" % e)
    for info in infos:
        if not _public(info[4][0]):
            raise ToolError("download refused: %s resolves to %s, not a public address (COAL_NET=open allows the host and its LAN)"
                            % (host, info[4][0]))


def _guarded_connect(address, *args, **kw):
    sock = socket.create_connection(address, *args, **kw)
    peer = sock.getpeername()[0]
    if not _public(peer):
        sock.close()
        raise ToolError("download refused: %s is not a public address (COAL_NET=open allows the host and its LAN)" % peer)
    return sock


_HANDLERS = []


def _handlers():
    """(HTTP handler, HTTPS handler, redirect handler) classes whose connections are checked. urllib.request and
    http.client (with ssl and email) cost a gateway process about 5 MiB, so they are imported by the first download."""
    if _HANDLERS:
        return _HANDLERS[0]
    import http.client
    import urllib.request

    class _Http(http.client.HTTPConnection):
        def __init__(self, *a, **kw):
            super().__init__(*a, **kw)
            self._create_connection = _guarded_connect

    class _Https(http.client.HTTPSConnection):
        def __init__(self, *a, **kw):
            super().__init__(*a, **kw)
            self._create_connection = _guarded_connect

    class _HttpHandler(urllib.request.HTTPHandler):
        def http_open(self, req):
            return self.do_open(_Http, req)

    class _HttpsHandler(urllib.request.HTTPSHandler):
        def https_open(self, req):
            return self.do_open(_Https, req, context=self._context)

    class _Redirects(urllib.request.HTTPRedirectHandler):
        def redirect_request(self, req, fp, code, msg, headers, newurl):
            if urllib.parse.urlsplit(newurl).scheme.lower() not in ("http", "https"):
                raise ToolError("download refused: redirect to %s" % newurl)
            _precheck(newurl)
            return super().redirect_request(req, fp, code, msg, headers, newurl)

    _HANDLERS.append((_HttpHandler, _HttpsHandler, _Redirects))
    return _HANDLERS[0]


def _precheck(url):
    """With a proxy in the way the connection goes to the proxy, so the target is checked by name here; without one the
    connection itself is checked as well (a name that resolves differently the second time does not get through)."""
    import urllib.parse
    if network_open():
        return
    parts = urllib.parse.urlsplit(url)
    if not parts.hostname:
        raise ToolError("url has no host")
    _check_name(parts.hostname, parts.port or (443 if parts.scheme.lower() == "https" else 80))


def fetch(url, timeout, limit):
    import urllib.error
    import urllib.parse
    import urllib.request
    http_handler, https_handler, redirects = _handlers()
    if urllib.parse.urlsplit(url).scheme.lower() not in ("http", "https"):
        raise ToolError("url must start with http:// or https://")
    _precheck(url)
    handlers = [redirects()] if not network_open() else []
    scheme = urllib.parse.urlsplit(url).scheme.lower()
    if not network_open() and scheme not in urllib.request.getproxies():     # direct connections: each one is checked too
        handlers += [http_handler(), https_handler()]
    opener = urllib.request.build_opener(*handlers)
    chunks, size = [], 0
    try:
        with opener.open(urllib.request.Request(url, headers={"User-Agent": "coal-gateway"}), timeout=timeout) as resp:
            while True:
                part = resp.read(65536)
                if not part:
                    break
                size += len(part)
                if size > limit:
                    raise ToolError("download exceeds max_bytes (%d)" % limit)
                chunks.append(part)
    except ToolError:
        raise
    except urllib.error.URLError as e:
        if isinstance(getattr(e, "reason", None), ToolError):
            raise e.reason
        raise ToolError("download failed: %s" % e)
    except (OSError, ValueError) as e:
        raise ToolError("download failed: %s" % e)
    return b"".join(chunks)
