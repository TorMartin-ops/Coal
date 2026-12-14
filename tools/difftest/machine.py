"""Guest access for the difftest suites: the small interface a suite needs from a machine.

    run(command, timeout_s=60) -> {"exit_code", "signal", "stdout", "stderr", "timed_out"}
    put(host_path, guest_path, mode=0o755)

GatewayMachine implements it over tools/harness/mcpclient (coal-mcp). Another runner can pass any object with
the same two methods, so the suites stay plain modules with run(machine). QEMU must be started under
host admission slots (tools/testkit/testkit/slots.py); the gateway takes one when it boots.
"""
import contextlib
import functools
import http.server
import os
import sys
import tempfile
import threading
import time

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "harness"))
from mcpclient import McpClient  # noqa: E402

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))


sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "testkit"))
from testkit import slots  # noqa: E402


@contextlib.contextmanager
def slot():
    """Hold one host admission slot for the block; the gateway started inside it inherits the slot instead of queueing."""
    s = slots.acquire("difftest")
    had = slots.HELD_ENV in os.environ
    os.environ.update(slots.held_env(s))
    try:
        yield
    finally:
        if not had:
            os.environ.pop(slots.HELD_ENV, None)
        s.release()


class UploadError(RuntimeError):
    """A guest upload did not complete; the message holds the evidence."""


class GatewayMachine:
    def __init__(self, build_dir, memory_mb=256):
        roots = os.pathsep.join([tempfile.gettempdir(), os.path.abspath(os.path.join(os.path.dirname(__file__), "..", ".."))])
        self.client = McpClient(build_dir, memory_mb=memory_mb, name="difftest",       # put_tree: wget from the host; put: host_path
                                env={"COAL_NET": "open", "COAL_HOST_ROOTS": roots})
        self.client.tool("coal_boot", timeout=120)

    def run(self, command, timeout_s=60, cwd=None):
        args = {"command": command, "timeout_ms": int(timeout_s * 1000), "head_bytes": 200000, "tail_bytes": 200000}
        if cwd:
            args["cwd"] = cwd
        r = self.client.call("tools/call", {"name": "coal_run", "arguments": args}, timeout=timeout_s + 60)
        if "error" in r:
            raise RuntimeError(r["error"])
        s = r["result"].get("structuredContent") or {}
        return {"exit_code": s.get("exit_code"), "signal": s.get("signal"),
                "stdout": (s.get("stdout") or {}).get("text", ""), "stderr": (s.get("stderr") or {}).get("text", ""),
                "timed_out": bool(s.get("timed_out"))}

    def put(self, host_path, guest_path, mode=0o755):
        self.client.tool("coal_write_file", path=guest_path, host_path=host_path, mode=oct(mode)[2:])

    def put_tree(self, host_dir, guest_dir, rel_paths):
        """Copy many files: the guest fetches them from a short-lived HTTP server on the host (QEMU's gateway
        10.0.2.2); about seven times faster than coal_write_file. A file that does not arrive is an error, never
        retried: UploadError carries the guest's wget status and messages, the host server's request log and the
        guest's network state, so the cause can be found instead of hidden."""
        log, errors, lock = [], [], threading.Lock()

        class Logged(http.server.SimpleHTTPRequestHandler):
            def log_request(self, code="-", size="-"):
                with lock:
                    log.append("%s %s %s -> %s %s" % (time.strftime("%H:%M:%S"), self.client_address[0], self.path, code, size))

            def log_message(self, *a):
                pass

            def handle(self):
                try:
                    super().handle()
                except Exception as e:                       # a reset or broken pipe from the guest side
                    with lock:
                        errors.append("%s %s: %r" % (time.strftime("%H:%M:%S"), self.client_address[0], e))
                    raise

        srv = http.server.ThreadingHTTPServer(("0.0.0.0", 0), functools.partial(Logged, directory=host_dir))
        srv.daemon_threads = True
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        port = srv.server_address[1]
        missing = []
        try:
            for i in range(0, len(rel_paths), 16):
                todo = rel_paths[i:i + 16]
                cmd = "; ".join(
                    "mkdir -p %s/%s; wget -O %s/%s http://10.0.2.2:%d/%s 2>>/tmp/wget.err; echo \"%s $?\" >>/tmp/wget.rc; "
                    "chmod 755 %s/%s" % (guest_dir, os.path.dirname(p) or ".", guest_dir, p, port, p, p, guest_dir, p) for p in todo)
                self.run("rm -f /tmp/wget.err /tmp/wget.rc; " + cmd, timeout_s=120)
                for p in todo:
                    if "ok" not in self.run("test -s %s/%s && echo ok" % (guest_dir, p))["stdout"]:
                        missing.append(p)
                if missing:
                    raise UploadError(self._upload_diagnostics(missing, guest_dir, port, log, errors, lock))
        finally:
            srv.shutdown()
            srv.server_close()
        return []

    def _upload_diagnostics(self, missing, guest_dir, port, log, errors, lock):
        def g(cmd):
            r = self.run(cmd, timeout_s=30)
            return (r["stdout"] + r["stderr"]).strip()
        with lock:
            served, broken = log[-40:], list(errors)
        parts = [
            "upload failed for %d file(s): %s" % (len(missing), ", ".join(missing[:8])),
            "host http server on port %d, last requests:\n  %s" % (port, "\n  ".join(served) or "(none: the guest never reached it)"),
            "host http server errors:\n  %s" % ("\n  ".join(broken) or "(none)"),
            "guest wget exit codes:\n%s" % g("cat /tmp/wget.rc 2>&1 | tail -n 20"),
            "guest wget messages:\n%s" % g("tail -n 20 /tmp/wget.err 2>&1"),
            "guest file state:\n%s" % g("ls -l %s/%s 2>&1 | tail -n 20" % (guest_dir, os.path.dirname(missing[0]) or ".")),
            "guest network state:\n%s" % g("(ip addr; ip route; cat /proc/net/tcp /proc/net/dev; cat /proc/meminfo | head -n 4) 2>&1 | head -n 60"),
            "guest kernel log tail:\n%s" % g("dmesg 2>&1 | tail -n 20"),
        ]
        text = "\n".join(parts)
        path = os.path.join(tempfile.gettempdir(), "difftest-upload-%d-%d.log" % (os.getpid(), int(time.time())))
        with open(path, "w") as f:
            f.write(text + "\n")
        return text + "\n(full diagnostics: %s)" % path

    def close(self):
        self.client.close()
