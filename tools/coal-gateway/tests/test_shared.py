"""The shared gateway (COAL_GATEWAY_SHARED=1): one loaded server forks a gateway per client. No VM is started here."""
import json
import os
import resource
import signal
import subprocess
import sys
import tempfile
import time
import unittest
import shutil

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "..", "..", "coal-mcp", "server.py")
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import shared  # noqa: E402


def ppid(pid):
    with open("/proc/%d/stat" % pid) as f:
        return int(f.read().rsplit(")", 1)[1].split()[1])


def alive(pid):
    try:
        with open("/proc/%d/stat" % pid) as f:
            return f.read().rsplit(")", 1)[1].split()[0] != "Z"
    except OSError:
        return False


def wait_for(cond, seconds=15):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if cond():
            return True
        time.sleep(0.02)
    return False


class Client:
    def __init__(self, sockets, build, extra=(), env=None, **popen):
        self.build = build
        e = dict(os.environ, COAL_GATEWAY_SHARED="1", COAL_GATEWAY_SHARED_DIR=sockets, COAL_GATEWAY_SHARED_IDLE_S="1", COAL_BUILD_DIR=build)
        e.update(env or {})
        self.p = subprocess.Popen([sys.executable, SERVER, "--log-dir", os.path.join(build, "runs")] + list(extra), stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=e, cwd=build, **popen)
        self.n = 0

    def call(self, method, params=None):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params or {}}).encode() + b"\n")
        self.p.stdin.flush()
        return json.loads(self.p.stdout.readline())["result"]

    def tool(self, name, **args):
        return self.call("tools/call", {"name": name, "arguments": args})

    def end(self):
        self.p.stdin.close()
        code = self.p.wait(20)
        self.p.stdout.close()
        self.err = self.p.stderr.read().decode()
        self.p.stderr.close()
        return code


class Shared(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="coal-shared-")
        self.addCleanup(shutil.rmtree, self.tmp, True)
        self.sockets = os.path.join(self.tmp, "s")

    def build(self, name):
        d = os.path.join(self.tmp, name)
        os.makedirs(d, exist_ok=True)
        return d

    def client(self, name, *a, **kw):
        return Client(self.sockets, self.build(name), *a, **kw)

    def servers(self):
        """Pids of the servers on this test's sockets."""
        out = []
        for n in os.listdir("/proc"):
            if n.isdigit():
                try:
                    with open("/proc/%s/cmdline" % n, "rb") as f:
                        args = f.read().split(b"\0")
                except OSError:
                    continue
                if any(a.endswith(b"shared.py") for a in args) and any(a.startswith(self.sockets.encode()) for a in args):
                    out.append(int(n))
        return out

    def sessions(self):
        pids = self.servers()
        return [p for p in pids if ppid(p) in pids and alive(p)]

    def test_two_clients_one_server_and_nothing_mixed(self):
        a, b = self.client("a"), self.client("b")
        for c in (a, b):
            self.assertEqual(c.call("initialize", {"protocolVersion": "2025-06-18"})["serverInfo"]["name"], "coal-mcp")
        kids = self.sessions()
        self.assertEqual(len(kids), 2)
        self.assertEqual(ppid(kids[0]), ppid(kids[1]))
        cwds = sorted(os.readlink("/proc/%d/cwd" % k) for k in kids)
        self.assertEqual(cwds, sorted([a.build, b.build]))                       # its own directory and, below, environment
        ids = [json.dumps(c.tool("coal_status")) for c in (a, b)]
        for c, text in zip((a, b), ids):
            with open(os.path.join(c.build, "workspace_id")) as f:
                self.assertIn(f.read().strip(), text)
        self.assertNotEqual(*ids)
        self.assertEqual(len(set(os.listdir(os.path.join(a.build, "runs")) + os.listdir(os.path.join(b.build, "runs")))), 2,
                         "two gateways forked in the same second share a run id")
        self.assertEqual((a.end(), b.end()), (0, 0))
        self.assertEqual(a.err + b.err, "")
        self.assertTrue(wait_for(lambda: not self.servers()), "the server stays although it is idle")
        self.assertEqual([n for n in os.listdir(self.sockets) if n.endswith(".sock")], [])

    def test_many_at_once_start_one_server(self):
        cs = [self.client("c%d" % i) for i in range(6)]
        for c in cs:
            c.call("ping")
        self.assertEqual(len({ppid(k) for k in self.sessions()}), 1)
        self.assertEqual([c.end() for c in cs], [0] * 6)

    def test_a_killed_client_ends_its_gateway_only(self):
        a = self.client("a")
        a.call("ping")
        first = self.sessions()
        b = self.client("b")
        b.call("ping")
        a.p.kill()
        self.assertTrue(wait_for(lambda: not alive(first[0])))
        a.p.wait()
        for f in (a.p.stdin, a.p.stdout, a.p.stderr):
            f.close()
        b.call("ping")
        self.assertEqual(b.end(), 0)

    def test_a_crashed_gateway_is_a_failure_of_its_client_only(self):
        a = self.client("a")
        a.call("ping")
        first = self.sessions()
        b = self.client("b")
        b.call("ping")
        os.kill(first[0], signal.SIGKILL)
        self.assertEqual(a.p.wait(15), 1)
        b.call("ping")
        self.assertEqual((a.end(), b.end()), (1, 0))

    def test_exit_status_and_stderr_of_a_bad_option(self):
        c = self.client("a", ["--no-such-option"])
        self.assertEqual(c.end(), 2)
        self.assertIn("--no-such-option", c.err)

    def test_a_caller_with_other_limits_gets_another_server_and_cannot_use_this_one(self):
        a = self.client("a")
        a.call("ping")
        hard = resource.getrlimit(resource.RLIMIT_NOFILE)[1]

        def confine():
            resource.setrlimit(resource.RLIMIT_NOFILE, (200, hard))
        b = self.client("b", preexec_fn=confine)
        b.call("ping")
        self.assertEqual(len({ppid(k) for k in self.sessions()}), 2)
        sock = [n for n in os.listdir(self.sockets) if n.endswith(".sock")][0]
        refused = subprocess.run([sys.executable, "-c", "import socket,sys; s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); "
                                  "sys.exit(0 if s.recv(1) == b'' else 1)", os.path.join(self.sockets, sock)],
                                 preexec_fn=lambda: resource.setrlimit(resource.RLIMIT_NOFILE, (201, hard)), timeout=20)
        self.assertEqual(refused.returncode, 0)
        self.assertEqual((a.end(), b.end()), (0, 0))

    def test_a_directory_others_can_write_is_not_used(self):
        os.mkdir(self.sockets, 0o700)
        os.chmod(self.sockets, 0o777)
        c = self.client("a")
        c.call("ping")
        self.assertEqual(self.servers(), [])                                     # served by its own process
        self.assertEqual(c.end(), 0)
        self.assertIn("not a private directory", c.err)

    def test_changed_code_or_import_time_setting_is_another_server(self):
        k = shared.key()
        self.assertEqual(k, shared.key())
        old = os.environ.get("COAL_FS_WINDOW")
        os.environ["COAL_FS_WINDOW"] = "7"
        try:
            self.assertNotEqual(k, shared.key())
        finally:
            del os.environ["COAL_FS_WINDOW"]
            if old is not None:
                os.environ["COAL_FS_WINDOW"] = old

    def test_a_gateway_costs_less_than_half_of_one_of_its_own(self):
        def private(pid):
            with open("/proc/%d/smaps_rollup" % pid) as f:
                return sum(int(l.split()[1]) for l in f if l.startswith(("Private_Dirty:", "Private_Clean:")))
        a, own = self.client("a"), self.client("own", env={"COAL_GATEWAY_SHARED": "0"})
        for c in (a, own):
            c.call("tools/list")
        got, alone = private(self.sessions()[0]) + private(a.p.pid), private(own.p.pid)
        self.assertLess(got * 2, alone, "%d KiB shared, %d KiB alone" % (got, alone))
        self.assertEqual((a.end(), own.end()), (0, 0))


if __name__ == "__main__":
    unittest.main()
