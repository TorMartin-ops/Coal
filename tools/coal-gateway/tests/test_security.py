"""Host-side defences from the security audit (reports/security_audit.md) that need no QEMU."""
import base64
import http.server
import os
import shutil
import sys
import tempfile
import threading
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import quiet                                             # noqa: E402,F401
from coal_gateway import hostfiles, machine, tools       # noqa: E402
from coal_gateway.errors import AgentError, ToolError    # noqa: E402


class Network(unittest.TestCase):
    """The guest's network is restricted unless the operator opts in."""

    def nic(self, **env):
        clean = {k: v for k, v in os.environ.items() if k not in ("COAL_NIC", "COAL_NET")}
        with mock.patch.dict(os.environ, dict(clean, **env), clear=True):
            return machine.nic_arg()

    def test_restricted_by_default(self):
        self.assertIn("restrict=on", self.nic())
        self.assertIn("restrict=on", self.nic(COAL_NET=""))
        self.assertIn("restrict=on", self.nic(COAL_NET="restricted"))

    def test_open_is_an_opt_in(self):
        self.assertNotIn("restrict", self.nic(COAL_NET="open"))

    def test_unknown_mode_is_refused(self):
        with self.assertRaises(ToolError):
            self.nic(COAL_NET="everything")

    def test_explicit_nic_wins(self):
        self.assertEqual(self.nic(COAL_NIC="user,model=e1000,id=u0", COAL_NET="restricted"), "user,model=e1000,id=u0")

    def test_boot_uses_it(self):
        with open(machine.__file__) as f:
            src = f.read()
        self.assertIn('"-nic", nic_arg()', src)
        self.assertNotIn('os.environ.get("COAL_NIC", "user', src)



class FakeAgent:
    """fs.read serves `data`; fs.write collects what was written."""

    def __init__(self, data=b""):
        self.data, self.written, self.hello = data, {}, {}

    def request(self, op, timeout=None, **kw):
        if op == "fs.read":
            piece = self.data[kw["offset"]:kw["offset"] + kw["limit"]]
            return {"data": base64.b64encode(piece).decode(), "len": len(piece), "size": len(self.data),
                    "eof": kw["offset"] + len(piece) >= len(self.data)}
        if op == "fs.write":
            piece = base64.b64decode(kw["data"])
            self.written[kw["path"]] = self.written.get(kw["path"], b"") + piece
            return {"written": len(piece)}
        if op == "fs.stat":
            raise AgentError({"message": "stat failed", "errno": 2})
        raise AssertionError(op)


class FakeMachine:
    def __init__(self, agent):
        self.agent = agent

    def need_agent(self):
        return self.agent


def call_tool(name, agent, **args):
    return tools.BY_NAME[name].fn(tools.Call(FakeMachine(agent), "t"), args)


class HostFiles(unittest.TestCase):
    """save_to and host_path stay under the allowed roots and out of the secrets filter's paths."""

    def setUp(self):
        self.t = os.path.realpath(tempfile.mkdtemp(prefix="hostfiles-"))
        self.root = os.path.join(self.t, "share")
        os.makedirs(os.path.join(self.root, ".ssh"))
        self.env = mock.patch.dict(os.environ, {"COAL_HOST_ROOTS": self.root, "COAL_CONTEXT_ROOTS": ""})
        self.env.start()

    def tearDown(self):
        self.env.stop()
        shutil.rmtree(self.t, ignore_errors=True)

    def test_read_file_with_save_to_is_not_read_only(self):
        ann = tools.BY_NAME["coal_read_file"].annotations
        self.assertFalse(ann["readOnlyHint"])
        self.assertTrue(ann["destructiveHint"])

    def test_save_to_inside_a_root(self):
        out = os.path.join(self.root, "out.bin")
        call_tool("coal_read_file", FakeAgent(b"guest bytes"), path="/x", save_to=out)
        with open(out, "rb") as f:
            self.assertEqual(f.read(), b"guest bytes")

    def test_save_to_outside_the_roots_or_into_a_secret_is_refused(self):
        for target in (os.path.join(self.t, "elsewhere.bin"), os.path.join(self.root, ".ssh", "authorized_keys"),
                       os.path.join(self.root, ".env"), os.path.join(self.root, "..", "escape.bin")):
            with self.assertRaises(ToolError, msg=target):
                call_tool("coal_read_file", FakeAgent(b"x"), path="/x", save_to=target)
            self.assertFalse(os.path.exists(target), target)

    def test_save_to_does_not_follow_a_symlink(self):
        victim = os.path.join(self.root, "victim.txt")
        with open(victim, "wb") as f:
            f.write(b"keep")
        os.symlink(victim, os.path.join(self.root, "link"))
        with self.assertRaises(ToolError):
            call_tool("coal_read_file", FakeAgent(b"x"), path="/x", save_to=os.path.join(self.root, "link"))
        with open(victim, "rb") as f:
            self.assertEqual(f.read(), b"keep")

    def save(self, target, data=b"guest", **args):
        return call_tool("coal_read_file", FakeAgent(data), path="/x", save_to=target, **args)

    def test_a_directory_that_may_be_mounted_may_not_be_written(self):
        """Its changes come back through a reviewed diff only."""
        out = os.path.join(self.root, "out.bin")
        with mock.patch.dict(os.environ, {"COAL_CONTEXT_ROOTS": self.root}):
            del os.environ["COAL_HOST_ROOTS"]
            with self.assertRaisesRegex(ToolError, "set COAL_HOST_ROOTS.*coal_context_apply"):
                self.save(out)
            self.assertFalse(os.path.exists(out))
            with open(out, "wb") as f:
                f.write(b"mine")
            agent = FakeAgent()
            call_tool("coal_write_file", agent, path="/x", host_path=out)       # reading it is what a mount allows too
            self.assertEqual(agent.written["/x"], b"mine")

    def test_save_to_never_writes_into_git(self):
        hooks = os.path.join(self.root, "repo", ".git", "hooks")
        os.makedirs(hooks)
        os.symlink(hooks, os.path.join(self.root, "innocent"))
        for target in (os.path.join(hooks, "x"), os.path.join(self.root, "innocent", "x")):
            with self.assertRaisesRegex(ToolError, "inside a .git directory"):
                self.save(target)
        self.assertEqual(os.listdir(hooks), [])

    def test_save_to_replaces_a_file_only_when_asked(self):
        out = os.path.join(self.root, "tool.sh")
        with open(out, "wb") as f:
            f.write(b"mine")
        os.chmod(out, 0o750)
        with self.assertRaisesRegex(ToolError, "pass overwrite=true"):
            self.save(out)
        with open(out, "rb") as f:
            self.assertEqual(f.read(), b"mine")
        self.save(out, overwrite=True)
        with open(out, "rb") as f:
            self.assertEqual((f.read(), os.stat(out).st_mode & 0o777), (b"guest", 0o750))

    def test_a_file_that_appears_during_the_save_is_not_replaced(self):
        out = os.path.join(self.root, "out.bin")
        with self.assertRaisesRegex(ToolError, "File exists"), hostfiles.host_output(out) as f:
            f.write(b"guest")
            with open(out, "wb") as mine:
                mine.write(b"mine")
        with open(out, "rb") as f:
            self.assertEqual(f.read(), b"mine")
        self.assertEqual(sorted(os.listdir(self.root)), [".ssh", "out.bin"])

    def test_a_directory_swapped_for_a_link_after_the_check(self):
        """By another program that may write in the root. The bytes stay out of the place the link names."""
        inside, outside = os.path.join(self.root, "d"), os.path.join(self.t, "outside")
        os.makedirs(outside)

        def swap(path, overwrite):
            os.rename(inside, inside + ".old")
            os.symlink(outside, inside)
        os.mkdir(inside)
        with mock.patch.object(hostfiles, "_existing", swap), self.assertRaisesRegex(ToolError, "d is a symlink"):
            self.save(os.path.join(inside, "x"))
        os.unlink(inside)
        os.mkdir(inside)
        with self.assertRaises(RuntimeError), hostfiles.host_output(os.path.join(inside, "x")):       # during the save
            os.rmdir(inside + ".old")
            swap(None, None)
            raise RuntimeError
        self.assertEqual((os.listdir(outside), os.listdir(inside + ".old")), ([], []))
        with self.assertRaisesRegex(ToolError, "does not exist"):
            self.save(os.path.join(self.root, "none", "x"))

    def test_a_save_that_fails_leaves_what_was_there(self):
        class Dies(FakeAgent):
            def request(self, op, timeout=None, **kw):
                if kw["offset"]:
                    raise ToolError("connection to Coal was lost")
                return dict(super().request(op, **kw), eof=False, size=1 << 20)

        old, new = os.path.join(self.root, "old"), os.path.join(self.root, "new")
        with open(old, "wb") as f:
            f.write(b"mine")
        for target in (old, new):
            with self.assertRaisesRegex(ToolError, "connection to Coal was lost"):
                call_tool("coal_read_file", Dies(b"g" * 9), path="/x", save_to=target, overwrite=True)
        with open(old, "rb") as f:
            self.assertEqual(f.read(), b"mine")
        self.assertEqual(sorted(os.listdir(self.root)), [".ssh", "old"])

    def test_host_path_rules(self):
        ok = os.path.join(self.root, "prog")
        with open(ok, "wb") as f:
            f.write(b"\x7fELF")
        agent = FakeAgent()
        call_tool("coal_write_file", agent, path="/usr/bin/prog", host_path=ok)
        self.assertEqual(agent.written["/usr/bin/prog"], b"\x7fELF")
        secret = os.path.join(self.root, ".ssh", "id_ed25519")
        outside = os.path.join(self.t, "outside.txt")
        for p in (secret, outside, os.path.join(self.root, "creds", ".env")):
            os.makedirs(os.path.dirname(p), exist_ok=True)
            with open(p, "wb") as f:
                f.write(b"secret")
            with self.assertRaises(ToolError, msg=p):
                call_tool("coal_write_file", FakeAgent(), path="/x", host_path=p)

    def test_off_without_roots(self):
        with mock.patch.dict(os.environ, {"COAL_HOST_ROOTS": "", "COAL_CONTEXT_ROOTS": ""}):
            with self.assertRaises(ToolError):
                call_tool("coal_read_file", FakeAgent(b"x"), path="/x", save_to=os.path.join(self.root, "a"))


class Quiet(http.server.SimpleHTTPRequestHandler):
    def log_message(self, *a):
        pass

    def do_GET(self):
        body = b"local service"
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


class Download(unittest.TestCase):
    """coal_download reaches public addresses only, unless the operator opened the network."""

    def setUp(self):
        self.srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Quiet)
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()
        self.url = "http://127.0.0.1:%d/x" % self.srv.server_address[1]
        clean = {k: v for k, v in os.environ.items() if not k.lower().endswith("_proxy") and k != "COAL_NET"}
        self.env = mock.patch.dict(os.environ, clean, clear=True)
        self.env.start()

    def tearDown(self):
        self.env.stop()
        self.srv.shutdown()
        self.srv.server_close()

    def test_loopback_and_private_addresses_are_refused(self):
        for url in (self.url, "http://localhost:%d/" % self.srv.server_address[1], "http://169.254.169.254/latest/meta-data/",
                    "http://10.0.0.1/", "http://[::1]:%d/" % self.srv.server_address[1]):
            agent = FakeAgent()
            with self.assertRaises(ToolError, msg=url) as e:
                call_tool("coal_download", agent, url=url, path="/tmp/f", timeout_s=2)
            self.assertIn("refused", str(e.exception))
            self.assertEqual(agent.written, {})

    def test_connection_is_checked_even_when_the_name_looked_public(self):
        with mock.patch.object(hostfiles, "_check_name", lambda host, port: None):      # as if DNS answered differently first
            with self.assertRaises(ToolError) as e:
                hostfiles.fetch(self.url, 2, 1 << 20)
        self.assertIn("refused", str(e.exception))

    def test_open_network_allows_the_host(self):
        with mock.patch.dict(os.environ, {"COAL_NET": "open"}):
            agent = FakeAgent()
            call_tool("coal_download", agent, url=self.url, path="/tmp/f", timeout_s=5)
        self.assertEqual(agent.written["/tmp/f"], b"local service")

    def test_scheme(self):
        with self.assertRaises(ToolError):
            call_tool("coal_download", FakeAgent(), url="file:///etc/passwd", path="/tmp/f")


if __name__ == "__main__":
    quiet.main()
