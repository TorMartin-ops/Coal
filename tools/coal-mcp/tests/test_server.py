#!/usr/bin/env python3
"""Tests for the stdio server (coal-mcp on the gateway core). Run: python3 tools/coal-mcp/tests/test_server.py

The end-to-end tests run the real agentd (built as a 32-bit Linux binary) on a
pty that is bridged to a unix socket, in place of QEMU's COM2.
"""
import base64
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "..", "server.py")
sys.path.insert(0, os.path.join(HERE, "..", "..", "coal-gateway", "tests"))

from support import HostAgent  # noqa: E402


def read(path):
    with open(path, "rb") as f:
        return f.read()


class Client:
    """Minimal MCP client over the server's stdio."""

    def __init__(self, *extra):
        self.build = tempfile.mkdtemp(prefix="coal-mcp-build-")
        self.p = subprocess.Popen([sys.executable, SERVER, "--build-dir", self.build, *extra],     # host files: the temp dir only
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=dict(os.environ, COAL_HOST_ROOTS=tempfile.gettempdir()))
        self.n = 0

    def send(self, method, params=None, notify=False):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if not notify:
            self.n += 1
            msg["id"] = self.n
        self.p.stdin.write(json.dumps(msg).encode() + b"\n")
        self.p.stdin.flush()

    def recv(self):
        return json.loads(self.p.stdout.readline())

    def call(self, method, params=None):
        self.send(method, params)
        return self.recv()

    def result(self, name, **args):
        return self.call("tools/call", {"name": name, "arguments": args})["result"]

    def tool(self, name, **args):
        r = self.result(name, **args)
        return r["isError"], r["content"][0]["text"]

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=10)
        self.p.stdout.close()
        shutil.rmtree(self.build, ignore_errors=True)


class InProcess(unittest.TestCase):
    """Gateway.handle called directly, to inject failures inside a tool."""

    def setUp(self):
        sys.path.insert(0, os.path.join(HERE, "..", "..", "coal-gateway"))
        from coal_gateway import cli, mcp, tools
        from coal_gateway.machine import Machine
        from coal_gateway.runlog import RunLog
        self.tmp = tempfile.mkdtemp(prefix="coal-mcp-inproc-")
        os.environ["COAL_BUILD_DIR"] = self.tmp
        machine = Machine()
        self.gw = mcp.Gateway(machine, RunLog(os.path.join(self.tmp, "runs"), lambda: machine.workspace_id),
                              {"name": "coal-mcp", "version": cli.repo_version()})
        self.tools = tools
        self.old = tools.BY_NAME["coal_ps"].fn
        tools.BY_NAME["coal_ps"].fn = lambda call, a: {}["exit"]

    def tearDown(self):
        self.tools.BY_NAME["coal_ps"].fn = self.old
        shutil.rmtree(self.tmp, ignore_errors=True)

    def call(self, method, params):
        return self.gw.handle({"jsonrpc": "2.0", "id": 1, "method": method, "params": params})

    def test_keyerror_in_a_tool_is_a_tool_result(self):
        r = self.call("tools/call", {"name": "coal_ps", "arguments": {}})
        self.assertNotIn("error", r)
        self.assertTrue(r["result"]["isError"])
        self.assertIn("KeyError", r["result"]["content"][0]["text"])

    def test_only_unknown_methods_are_32601(self):
        self.assertEqual(self.call("nope", {})["error"]["code"], -32601)

    def test_version_comes_from_the_repo(self):
        from coal_gateway.machine import SRC_DIR
        ver = read(os.path.join(SRC_DIR, "VERSION")).decode().strip()
        self.assertEqual(self.gw.server_info["version"], ver)

    def test_every_call_is_logged_with_its_run_id(self):
        self.call("tools/call", {"name": "coal_ps", "arguments": {"run_id": "r1"}})
        self.call("tools/call", {"name": "coal_status", "arguments": {"run_id": "r1"}})
        with open(os.path.join(self.tmp, "runs", "r1.jsonl")) as f:
            rows = [json.loads(l) for l in f]
        self.assertEqual([(r["seq"], r["tool"], r["is_error"]) for r in rows],
                         [(1, "coal_ps", True), (2, "coal_status", False)])
        self.assertEqual(rows[0]["workspace_id"], self.gw.machine.workspace_id)

    def test_an_unknown_argument_is_refused_with_the_closest_name(self):
        ran = []
        for name, args, want in (("coal_run", {"command": "x", "timeout": 5}, 'unknown argument "timeout"; did you mean timeout_ms?'),
                                 ("coal_run", {"command": "x", "timeout_s": 5}, "did you mean timeout_ms?"),
                                 ("coal_boot", {"timeout": 5}, "did you mean timeout_s?"),
                                 ("coal_boot", {"timeout_ms": 5}, "did you mean timeout_s?"),
                                 ("coal_run", {"command": "x", "working_dir": "/src"}, "did you mean cwd?"),
                                 ("coal_run", {"cmd": "x"}, "did you mean command?"),
                                 ("coal_ls", {"workspace": "x"}, "did you mean workspace_id?"),
                                 ("coal_ps", {"zzz": 1}, 'unknown argument "zzz". Nothing was done. Accepted: workspace_id, run_id')):
            t, old = self.tools.BY_NAME[name], self.tools.BY_NAME[name].fn
            t.fn = lambda call, a: ran.append(a) or "ran"
            try:
                r = self.call("tools/call", {"name": name, "arguments": args})["result"]
            finally:
                t.fn = old
            self.assertTrue(r["isError"], "%s %s was accepted" % (name, args))
            self.assertIn(want, r["content"][0]["text"])
        self.assertEqual(ran, [])

    def test_env_that_agentd_would_drop_is_refused(self):
        sent = []
        agent = type("Agent", (), {"boot_seq": 1, "hello": {}, "request": lambda self, op, **kw: sent.append(kw["env"]) or {}})()
        m = self.gw.machine
        m.agent, m.attached = agent, True
        many, big = {"E%d" % i: "" for i in range(17)}, {"E": "x" * 2048}
        try:
            for hello, env, why in (({}, many, "16 entries"), ({}, big, "2 KiB"), ({"env_max": 16}, many, "17 entries and agentd takes 16"),
                                    ({"env_max": 16}, {"": "x"}, "without a name")):
                agent.hello = hello
                for tool in ("coal_run", "coal_spawn"):
                    r = self.call("tools/call", {"name": tool, "arguments": {"command": "x", "env": env}})["result"]
                    self.assertTrue(r["isError"])
                    self.assertIn(why, r["content"][0]["text"])
            self.assertEqual(sent, [])
            agent.hello = {"env_max": 512}
            self.call("tools/call", {"name": "coal_run", "arguments": {"command": "x", "env": dict(many, **big)}})
            self.assertEqual(sent, [dict(many, **big)])
        finally:
            m.agent, m.attached = None, False

    def test_a_copy_of_a_copy_is_addressed_by_its_workspace_id(self):
        from coal_gateway import vmfork
        from coal_gateway.machine import Machine

        def copies(m, n):
            for i in range(n):
                c = Machine(attach=None)
                c.ws_override = "%s-f%d" % (m.workspace_id, i + 1)
                m.children[c.workspace_id] = c
            m.branch = vmfork.Branch(None, list(m.children.values()), {})
            return m.branch.children
        top = self.gw.machine
        ws = top.workspace_id
        grand = copies(copies(top, 2)[0], 2)[1]
        for want in (ws, ws + "-f2", ws + "-f1", ws + "-f1-f2"):
            r = self.call("tools/call", {"name": "coal_status", "arguments": {"workspace_id": want}})["result"]
            self.assertFalse(r["isError"], r["content"][0]["text"])
            self.assertEqual(r["structuredContent"]["workspace_id"], want)
        r = self.call("tools/call", {"name": "coal_status", "arguments": {"workspace_id": ws + "-f2-f1"}})["result"]
        self.assertIn("serves %s, %s-f1, %s-f1-f1, %s-f1-f2, %s-f2" % ((ws,) * 5), r["content"][0]["text"])
        r = self.call("tools/call", {"name": "coal_branch_commit", "arguments": {"child": ws + "-f1-f2"}})["result"]
        self.assertIn("commit it there first (workspace_id=%s-f1)" % ws, r["content"][0]["text"])
        # a call to the copy of a copy keeps the outer branch: it is not idle
        aborted = threading.Event()
        top.branch_abort = lambda: (setattr(top, "branch", None), aborted.set())
        for m in top.family():
            m.last_used = time.monotonic() - 100
        grand.last_used = time.monotonic() + 1000
        vmfork._watch_idle(top, top.branch, 0.4)
        self.assertFalse(aborted.wait(1), "the branch was aborted while a copy of a copy was in use")
        grand.last_used -= 2000
        self.assertTrue(aborted.wait(10))

    def test_structured_diff_holds_the_diff(self):
        d = {"diff_sha256": "ab", "changes": [{"path": "a", "status": "modified"}], "unsupported": [], "diff": "--- a/a\n+++ b/a\n+new\n"}
        self.gw.machine.ctx = type("Ctx", (), {"client": None, "diff": lambda self, name: d})()
        r = self.call("tools/call", {"name": "coal_context_diff", "arguments": {"name": "proj"}})["result"]
        self.assertEqual(r["structuredContent"], d)
        self.assertIn(d["diff"], r["content"][0]["text"])
        self.gw.machine.agent = type("Agent", (), {"boot_seq": 1})()     # the VM was booted again or restored
        r = self.call("tools/call", {"name": "coal_context_diff", "arguments": {"name": "proj"}})["result"]
        self.assertIn("mount again, after coal_restore under another name", r["content"][0]["text"])
        self.gw.machine.agent = None

    def test_every_listed_argument_is_accepted(self):
        for t in self.tools.TOOLS:
            t.check_names(dict.fromkeys(t.listing()["inputSchema"]["properties"]))

    def test_bad_run_id_and_workspace_id(self):
        self.assertEqual(self.call("tools/call", {"name": "coal_status", "arguments": {"run_id": "../x"}})["error"]["code"], -32602)
        r = self.call("tools/call", {"name": "coal_status", "arguments": {"workspace_id": "ws-nope"}})["result"]
        self.assertTrue(r["isError"])
        self.assertIn("unknown workspace_id", r["content"][0]["text"])


class Protocol(unittest.TestCase):
    def setUp(self):
        self.c = Client()

    def tearDown(self):
        self.c.close()

    def test_legacy_handshake(self):
        r = self.c.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                       "clientInfo": {"name": "t", "version": "0"}})["result"]
        self.assertEqual(r["protocolVersion"], "2025-06-18")
        self.assertEqual(r["serverInfo"]["name"], "coal-mcp")
        self.assertIn("tools", r["capabilities"])
        self.c.send("notifications/initialized", notify=True)
        self.assertEqual(self.c.call("ping")["result"], {})

    def test_unknown_version_falls_back_to_latest_legacy(self):
        r = self.c.call("initialize", {"protocolVersion": "1999-01-01"})["result"]
        self.assertEqual(r["protocolVersion"], "2025-11-25")

    def test_tools_list(self):
        tools = self.c.call("tools/list")["result"]["tools"]
        names = {t["name"] for t in tools}
        for n in ("coal_boot", "coal_shutdown", "coal_reboot", "coal_run", "coal_read_file",
                  "coal_write_file", "coal_ls", "coal_ps", "coal_sysinfo", "coal_kernel_log",
                  "coal_screen", "coal_build", "coal_guide", "coal_snapshot", "coal_restore", "coal_reset",
                  "coal_spawn", "coal_jobs", "coal_job_status", "coal_job_output", "coal_job_signal",
                  "coal_stat", "coal_mkdir", "coal_remove", "coal_keys", "coal_status", "coal_download"):
            self.assertIn(n, names)
        for t in tools:
            self.assertEqual(t["inputSchema"]["type"], "object")
            self.assertTrue(t["description"])

    def test_guide_resource_and_instructions(self):
        init = self.c.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                          "clientInfo": {"name": "t", "version": "1"}})["result"]
        self.assertIn("coal_snapshot", init["instructions"])
        self.assertIn("resources", init["capabilities"])
        uri = self.c.call("resources/list")["result"]["resources"][0]["uri"]
        text = self.c.call("resources/read", {"uri": uri})["result"]["contents"][0]["text"]
        self.assertIn("RECOVERY", text)
        err, text = self.c.tool("coal_guide")
        self.assertFalse(err)
        self.assertIn("/sbin/init", text)

    def test_snapshot_names_are_validated(self):
        for bad in ("../x", "a/b", "", ".hidden", "x" * 65):
            r = self.c.call("tools/call", {"name": "coal_snapshot", "arguments": {"name": bad}})["result"]
            err = r["isError"]
            self.assertTrue(err, bad)

    def test_modern_era(self):
        meta = {"io.modelcontextprotocol/protocolVersion": "2026-07-28",
                "io.modelcontextprotocol/clientCapabilities": {}}
        r = self.c.call("server/discover", {"_meta": meta})["result"]
        self.assertEqual(r["resultType"], "complete")
        self.assertIn("2026-07-28", r["supportedVersions"])
        r = self.c.call("tools/list", {"_meta": meta})["result"]
        self.assertEqual(r["resultType"], "complete")
        bad = dict(meta, **{"io.modelcontextprotocol/protocolVersion": "1900-01-01"})
        e = self.c.call("tools/list", {"_meta": bad})["error"]
        self.assertEqual(e["code"], -32022)
        self.assertIn("2026-07-28", e["data"]["supported"])

    def test_errors(self):
        self.assertEqual(self.c.call("no/such")["error"]["code"], -32601)
        self.assertEqual(self.c.call("tools/call", {"name": "nope"})["error"]["code"], -32602)
        err, text = self.c.tool("coal_run", command="true")      # VM not booted
        self.assertTrue(err)
        self.assertIn("coal_boot", text)
        self.c.p.stdin.write(b"not json\n")
        self.c.p.stdin.flush()
        self.assertEqual(self.c.recv()["error"]["code"], -32700)


class EndToEnd(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.host = HostAgent()
        cls.tmp = cls.host.tmp
        cls.c = Client("--attach", cls.host.address)

    @classmethod
    def tearDownClass(cls):
        cls.c.close()
        cls.host.close()

    def test_run(self):
        err, text = self.c.tool("coal_run", command="echo out; echo err >&2; exit 7")
        self.assertFalse(err)
        self.assertIn("exit code: 7", text)
        self.assertIn("out", text)
        self.assertIn("--- stderr ---\nerr", text)

    def test_run_timeout(self):
        err, text = self.c.tool("coal_run", command="sleep 30", timeout_ms=400)
        self.assertFalse(err)
        self.assertIn("timed out", text)

    def test_file_roundtrip_binary_and_large(self):
        payload = bytes(range(256)) * 1000                    # 256000 bytes, several chunks
        path = os.path.join(self.tmp, "blob.bin")
        err, text = self.c.tool("coal_write_file", path=path,
                                content_base64=base64.b64encode(payload).decode())
        self.assertFalse(err, text)
        self.assertEqual(read(path), payload)
        out = os.path.join(self.tmp, "back.bin")
        err, text = self.c.tool("coal_read_file", path=path, max_bytes=len(payload), save_to=out)
        self.assertFalse(err, text)
        self.assertEqual(read(out), payload)

    def test_multi_megabyte_roundtrip_and_save_to_fetches_everything(self):
        payload = os.urandom(3 * 1024 * 1024 + 123)
        src = os.path.join(self.tmp, "src.bin")
        with open(src, "wb") as f:
            f.write(payload)
        path = os.path.join(self.tmp, "big.bin")
        err, text = self.c.tool("coal_write_file", path=path, host_path=src)
        self.assertFalse(err, text)
        self.assertEqual(read(path), payload)
        out = os.path.join(self.tmp, "big.out")
        err, text = self.c.tool("coal_read_file", path=path, save_to=out)      # no max_bytes: whole file
        self.assertFalse(err, text)
        self.assertEqual(read(out), payload)
        err, text = self.c.tool("coal_read_file", path=path, save_to=out, offset=1000000, max_bytes=200000)
        self.assertTrue(err, text)
        self.assertIn("overwrite=true", text)
        self.assertEqual(read(out), payload)
        err, text = self.c.tool("coal_read_file", path=path, save_to=out, offset=1000000, max_bytes=200000, overwrite=True)
        self.assertEqual(read(out), payload[1000000:1200000])

    def test_replacing_a_file_keeps_its_permissions(self):
        path = os.path.join(self.tmp, "script.sh")

        def mode():
            return os.stat(path).st_mode & 0o7777
        for args, want in (({}, 0o644), ({"mode": "755"}, 0o755), ({}, 0o755), ({"append": True}, 0o755), ({"mode": "600"}, 0o600),
                           ({}, 0o600), ({"mode": 0o644}, 0o644)):
            err, text = self.c.tool("coal_write_file", path=path, content="#!/bin/sh\necho hi\n", **args)
            self.assertFalse(err, text)
            self.assertEqual(oct(mode()), oct(want), "after a write with %s" % args)
            self.assertNotIn("mode", text)
        link = os.path.join(self.tmp, "link.sh")                 # a link is replaced as before, not given the link's own 0777
        os.symlink(path, link)
        err, text = self.c.tool("coal_write_file", path=link, content="x")
        self.assertEqual((os.path.islink(link), oct(os.stat(link).st_mode & 0o7777)), (False, oct(0o644)), text)
        self.assertIn("replaces a symbolic link", text)

    def test_a_setuid_bit_is_not_dropped_in_silence(self):
        path = os.path.join(self.tmp, "su")
        for kept in (0o4755, 0o2755, 0o6711):
            with open(path, "w") as f:
                f.write("old")
            os.chmod(path, kept)
            err, text = self.c.tool("coal_write_file", path=path, content="new")
            self.assertEqual(os.stat(path).st_mode & 0o7777, kept & 0o777, text)
            self.assertIn('its mode was %o and is now %o, give mode="%o" to keep it' % (kept, kept & 0o777, kept), text)
            err, text = self.c.tool("coal_write_file", path=path, content="new", mode="%o" % kept)
            self.assertEqual((os.stat(path).st_mode & 0o7777, "mode" in text), (kept, False), text)

    def test_run_kills_the_whole_process_group_on_timeout(self):
        err, text = self.c.tool("coal_run", command="sleep 3137 & sleep 3138 | sleep 3139", timeout_ms=500)
        self.assertIn("timed out", text)
        # The contract: when the timed-out reply arrives, no process of the job's group is left. Checked at once, with no
        # retry. A killed process nobody has reaped yet (state Z, empty command line) is not running and does not count.
        ps = subprocess.run(["ps", "-eo", "pid=,stat=,args="], stdout=subprocess.PIPE, text=True).stdout
        left = [l for l in ps.splitlines() if re.search(r"sleep 313[789]$", l) and not l.split(None, 2)[1].startswith("Z")]
        self.assertEqual(left, [])

    def test_background_job_does_not_hold_the_call(self):
        t = time.time()
        err, text = self.c.tool("coal_run", command="sleep 20 & echo started", timeout_ms=10000)
        self.assertLess(time.time() - t, 5)
        self.assertIn("started", text)
        subprocess.run(["pkill", "-f", "^sleep 20$"])  # the job was left running on purpose

    def test_huge_output_never_hangs_and_is_flagged(self):
        err, text = self.c.tool("coal_run", command="head -c 3000000 /dev/zero | tr '\\0' x; echo done >&2",
                                timeout_ms=30000)
        self.assertIn("exit code: 0", text)
        self.assertIn("output truncated", text)
        self.assertIn("done", text)
        self.assertIn("of 3000000 bytes", text)
        self.assertLess(len(text), 20000)             # head and tail only; the rest is in the VM

    def test_errno_text_on_write_failure(self):
        err, text = self.c.tool("coal_write_file", path="/nonexistent-dir/x", content="x")
        self.assertTrue(err)
        self.assertIn("No such file or directory", text)
        self.assertIn("errno 2", text)

    def test_failed_write_leaves_no_partial_file(self):
        path = os.path.join(self.tmp, "keep.txt")
        self.c.tool("coal_write_file", path=path, content="original")
        err, text = self.c.tool("coal_write_file", path=path, content_base64="!!!")
        self.assertTrue(err)
        self.assertEqual(read(path), b"original")
        self.assertEqual([n for n in os.listdir(self.tmp) if ".agentd-" in n], [])

    def test_numbers_are_checked_not_clamped(self):
        err, text = self.c.tool("coal_run", command="true", timeout_ms="soon")
        self.assertTrue(err)
        self.assertIn("timeout_ms must be a number", text)
        err, text = self.c.tool("coal_read_file", path="/etc/hostname", offset="x")
        self.assertTrue(err)

    def test_text_append_and_offset(self):
        path = os.path.join(self.tmp, "t.txt")
        self.c.tool("coal_write_file", path=path, content="héllo ")
        self.c.tool("coal_write_file", path=path, content="wörld", append=True)
        err, text = self.c.tool("coal_read_file", path=path)
        self.assertTrue(text.endswith("héllo wörld"), text)
        err, text = self.c.tool("coal_read_file", path=path, offset=7, max_bytes=1)
        self.assertTrue(text.endswith("\nw"), text)

    def test_missing_file_is_tool_error(self):
        err, text = self.c.tool("coal_read_file", path="/nonexistent/x")
        self.assertTrue(err)
        self.assertIn("errno 2", text)

    def test_ls_ps_sysinfo(self):
        err, text = self.c.tool("coal_ls", path=self.tmp)
        self.assertIn("agentd", text)
        err, text = self.c.tool("coal_ps")
        self.assertIn("PID", text)
        err, text = self.c.tool("coal_sysinfo")
        self.assertIn("Linux", text)

    def test_run_reports_a_structured_envelope(self):
        r = self.c.result("coal_run", command="echo hi; exit 3", cwd="/tmp", env={"X": "1"})
        d = r["structuredContent"]
        self.assertEqual((d["exit_code"], d["signal"], d["timed_out"], d["killed_by"], d["cwd"]),
                         (3, 0, False, None, "/tmp"))
        self.assertEqual((d["stdout"]["text"], d["stdout"]["bytes_total"], d["stdout"]["truncated"]), ("hi\n", 3, False))
        self.assertIn("duration_ms", d)
        t = self.c.result("coal_run", command="sleep 30", timeout_ms=300)["structuredContent"]
        self.assertEqual((t["timed_out"], t["killed_by"]), (True, "timeout"))

    def test_no_output_placeholder_and_noninteractive_env(self):
        err, text = self.c.tool("coal_run", command="true")
        self.assertIn("(no output)", text)
        err, text = self.c.tool("coal_run", command='echo "$PAGER $EDITOR $CI $TERM $GIT_TERMINAL_PROMPT"; cat; echo eof')
        self.assertIn("cat true 1 dumb 0", text)
        self.assertIn("eof", text)                       # cat saw /dev/null and ended

    def test_job_lifecycle(self):
        err, text = self.c.tool("coal_spawn", command="echo started; sleep 0.3; echo finished")
        self.assertFalse(err, text)
        handle = self.c.result("coal_jobs")["structuredContent"]["jobs"][0]["job_id"]
        self.assertRegex(handle, r"j[0-9a-f]{8}-\d+")
        err, text = self.c.tool("coal_job_status", job_id=handle, wait_ms=5000)
        self.assertIn("exited, exit code 0", text)
        err, text = self.c.tool("coal_job_output", job_id=handle)
        self.assertIn("started\nfinished", text)
        self.assertEqual(self.c.result("coal_job_output", job_id=handle)["structuredContent"]["text"], "started\nfinished\n")
        err, text = self.c.tool("coal_job_output", job_id=handle, offset=8)
        self.assertTrue(text.endswith("finished\n"), text)
        err, text = self.c.tool("coal_job_status", job_id=handle, release=True)
        self.assertIn("released", text)
        err, text = self.c.tool("coal_job_status", job_id=handle)
        self.assertTrue(err)
        err, text = self.c.tool("coal_job_status", job_id="nonsense")
        self.assertTrue(err)

    def test_job_signal(self):
        self.c.tool("coal_spawn", command="sleep 60")
        handle = self.c.result("coal_jobs")["structuredContent"]["jobs"][-1]["job_id"]
        err, text = self.c.tool("coal_job_signal", job_id=handle)
        self.assertFalse(err, text)
        err, text = self.c.tool("coal_job_status", job_id=handle, wait_ms=5000)
        self.assertIn("killed by signal", text)

    def test_stat_mkdir_remove(self):
        d = os.path.join(self.tmp, "a", "b")
        err, text = self.c.tool("coal_mkdir", path=d, parents=True)
        self.assertFalse(err, text)
        s = self.c.result("coal_stat", path=d)["structuredContent"]
        self.assertEqual(s["type"], "dir")
        err, text = self.c.tool("coal_remove", path=os.path.join(self.tmp, "a"))
        self.assertTrue(err)                              # not empty
        err, text = self.c.tool("coal_remove", path=os.path.join(self.tmp, "a"), recursive=True)
        self.assertFalse(err, text)
        err, text = self.c.tool("coal_stat", path=d)
        self.assertTrue(err)

    def test_survives_reconnect(self):
        self.c.tool("coal_run", command="true")
        self.c.close()
        type(self).c = Client("--attach", self.host.address)
        err, text = self.c.tool("coal_run", command="echo again")
        self.assertIn("again", text)


if __name__ == "__main__":
    unittest.main()
