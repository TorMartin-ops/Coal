#!/usr/bin/env python3
"""A recorded session, forked and replayed through the MCP tool path (tools/call over the stdio server), not the Python API.

    mcp_fork_test.py --build-dir BUILD

Calls coal_session_start, coal_session_run, coal_session_end, coal_session_fork, coal_session_start with the snapshot, coal_session_run,
coal_session_end and coal_session_replay on the child's bundle. Also checks that tools/list names coal_fork (the VM fork) and
coal_session_fork (this one) once each: the two once shared a name and the session fork could not be called."""
import argparse
import json
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SERVER = os.path.join(HERE, "..", "coal-mcp", "server.py")
failures = []


def check(name, cond, detail=""):
    print(("ok " if cond else "FAIL ") + name + ("" if cond else " " + str(detail)), flush=True)
    if not cond:
        failures.append(name)


class Client:
    def __init__(self, build_dir):
        self.p = subprocess.Popen([sys.executable, SERVER, "--build-dir", build_dir], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
        self.n = 0
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "mcp_fork_test", "version": "1"}})

    def rpc(self, method, params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        while True:
            msg = json.loads(self.p.stdout.readline())
            if msg.get("id") == self.n:
                return msg

    def tool(self, name, **args):
        r = self.rpc("tools/call", {"name": name, "arguments": args})["result"]
        return r["isError"], r["content"][0]["text"], r.get("structuredContent") or {}

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=60)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    c = Client(a.build_dir)
    try:
        names = [t["name"] for t in c.rpc("tools/list", {})["result"]["tools"]]
        check("tools/list names every tool once", len(names) == len(set(names)), sorted(n for n in set(names) if names.count(n) > 1))
        check("coal_fork and coal_session_fork are both listed", "coal_fork" in names and "coal_session_fork" in names)

        err, text, _ = c.tool("coal_session_start")
        check("session starts", not err, text)
        for cmd in ("echo parent one > /tmp/note", "cat /tmp/note; echo two >> /tmp/note", "echo after the fork point > /tmp/late"):
            err, text, d = c.tool("coal_session_run", command=cmd)
            check("parent step: " + cmd, not err, text)
        err, text, d = c.tool("coal_session_end")
        check("parent session ends and replays", not err and d.get("steps") == 3, text)
        parent = d.get("bundle")

        err, text, d = c.tool("coal_session_fork", bundle=parent, after_step=2)
        check("coal_session_fork through tools/call", not err and len(d.get("snapshot", "")) == 64, text)
        snap = d.get("snapshot")

        err, text, _ = c.tool("coal_session_start", snapshot=snap)
        check("a child starts from the snapshot", not err, text)
        err, text, d = c.tool("coal_session_run", command="cat /tmp/note; if test -e /tmp/late; then echo LATE; else echo nolate; fi; echo child > /tmp/child")
        check("the child has the parent's state up to the fork and not later", not err and "parent one" in text and "two" in text and "nolate" in text and "LATE" not in text.replace("nolate", ""), text)
        err, text, d = c.tool("coal_session_end")
        check("the child ends and replays", not err, text)
        child = d.get("bundle")

        err, text, d = c.tool("coal_session_replay", bundle=child)
        check("the child's bundle replays alone", not err and d.get("identical") is True, text)
        print("replay restarts after a stall: %s" % d.get("stalls", 0))
    finally:
        c.close()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
