#!/usr/bin/env python3
"""The MCP part of the demo: record a session, replay it, fork it, replay the branches.

    demo_session.py --build-dir DIR

DIR holds kernel.bin and disk.pristine.img (make_root.py makes it). Talks to tools/coal-mcp/server.py over stdio, like
tools/coal-gateway/examples/quickstart.py, and calls coal_session_start, coal_session_write, coal_session_run, coal_session_end,
coal_session_replay and coal_session_fork. Exits 1 if any check fails."""
import argparse
import json
import os
import re
import subprocess
import sys
import time

SERVER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "coal-mcp", "server.py")
ENV = "export HOME=/tmp GIT_AUTHOR_NAME=demo GIT_AUTHOR_EMAIL=demo@example.org GIT_COMMITTER_NAME=demo GIT_COMMITTER_EMAIL=demo@example.org " \
      "GIT_AUTHOR_DATE='2026-01-01T00:00:00Z' GIT_COMMITTER_DATE='2026-01-01T00:00:00Z' PATH=/usr/bin:/bin"

HELLO_C = '#include <stdio.h>\nint main(void) { printf("hello from a C program built in the guest\\n"); return 0; }\n'

failed = []


def say(text=""):
    print(text, flush=True)


def check(name, ok, detail=""):
    say("%s %s" % ("ok  " if ok else "FAIL", name))
    if not ok:
        say("     " + str(detail)[:600])
        failed.append(name)


class Client:
    def __init__(self, build_dir):
        self.p = subprocess.Popen([sys.executable, SERVER, "--build-dir", build_dir], stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, text=True)
        self.n = 0
        self.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "demo", "version": "1"}})

    def rpc(self, method, params):
        self.n += 1
        self.p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": self.n, "method": method, "params": params}) + "\n")
        self.p.stdin.flush()
        while True:
            msg = json.loads(self.p.stdout.readline())
            if msg.get("id") == self.n:
                return msg["result"]

    def tool(self, name, **args):
        r = self.rpc("tools/call", {"name": name, "arguments": args})
        text = r["content"][0]["text"]
        if r.get("isError"):
            raise SystemExit("%s failed: %s" % (name, text))
        return text

    def close(self):
        self.p.stdin.close()
        self.p.wait(timeout=60)


def bundle_of(text):
    return re.search(r"bundle: (\S+)", text).group(1)


def stdout_of(step_text):
    return step_text.split("--- stdout ---\n", 1)[1].split("--- stderr ---", 1)[0]


def short(text, width=110):
    """The replay report with each step line cut to one line."""
    return "\n".join(l if len(l) <= width else l[:width - 3] + "..." for l in text.rstrip().splitlines())


def insns(text):
    m = re.search(r"(\d+) instructions|instruction (\d+)", text)
    return int(m.group(1) or m.group(2))


def timed(label, fn):
    t = time.time()
    r = fn()
    say("     (%s: %.0f s)" % (label, time.time() - t))
    return r


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    c = Client(os.path.abspath(a.build_dir))
    try:
        say("== 1. Record: a fresh guest, steps sent one by one over the agent link")
        c.tool("coal_session_start", seed=1)
        c.tool("coal_session_write", path="/tmp/hello.c", content=HELLO_C)
        steps = [
            ("git init, one commit", ENV + "; mkdir -p /tmp/w && cd /tmp/w && git init -q --template= . && echo base > a.txt && git add a.txt && git commit -q -m base && git log --oneline"),
            ("compile and run a C program", ENV + "; cd /tmp/w && gcc -O1 -o hello /tmp/hello.c && ./hello"),
            ("fingerprint of the repository", ENV + "; cd /tmp/w && git rev-parse HEAD && sha256sum hello | cut -c1-16"),
        ]
        outs = []
        for label, cmd in steps:
            r = timed(label, lambda cmd=cmd: c.tool("coal_session_run", command=cmd, timeout_s=300))
            say(r.rstrip())
            outs.append(r)
            check(label + ": exit code 0", "exit code 0" in r.splitlines()[0], r)
        check("the C program ran", "hello from a C program built in the guest" in outs[1])
        end = timed("end: stops the guest and replays the recording once", lambda: c.tool("coal_session_end"))
        say(end.rstrip())
        parent = bundle_of(end)
        check("end reports an identical replay", "replayed identically" in end, end)

        say("")
        say("== 2. Replay: a new guest boots from the log alone, no host involved")
        rep = timed("replay", lambda: c.tool("coal_session_replay", bundle=parent))
        say(short(rep))
        check("replay is identical", rep.startswith("session replay identical"), rep)
        check("the replay ends at the recorded instruction count (%d)" % insns(end), insns(rep) == insns(end), (end, rep))

        say("")
        say("== 3. Fork after the last step (4) into two branches")
        fk = timed("fork: re-runs the steps once to take a snapshot", lambda: c.tool("coal_session_fork", bundle=parent, after_step=4))
        say(fk.rstrip())
        snap = re.search(r"snapshot=(\w+)", fk).group(1)
        branches = {}
        for name, cmd in (("A", "cd /tmp/w && echo 'change from A' >> a.txt && git commit -q -am 'branch A' && git log --oneline && git rev-parse HEAD"),
                          ("B", "cd /tmp/w && echo 'change from B' > b.txt && git add b.txt && git commit -q -m 'branch B' && git log --oneline && git rev-parse HEAD")):
            c.tool("coal_session_start", snapshot=snap)
            r = c.tool("coal_session_run", command=ENV + "; " + cmd, timeout_s=120)
            say("-- branch %s" % name)
            say(r.rstrip())
            e = c.tool("coal_session_end")
            check("branch %s recorded and replayed identically" % name, "replayed identically" in e, e)
            branches[name] = (bundle_of(e), stdout_of(r))
        ha, hb = branches["A"][1].split()[-1], branches["B"][1].split()[-1]
        check("the branches diverge: different commits on top of the same parent", ha != hb and "base" in branches["A"][1] and "base" in branches["B"][1], branches)
        say("     parent commit (step 4): %s" % outs[2].split("--- stdout ---\n")[1].split()[0][:12])
        say("     branch A head %s, branch B head %s" % (ha[:12], hb[:12]))

        say("")
        say("== 4. Each branch replays alone from its own log")
        for name in ("A", "B"):
            r = timed("replay branch " + name, lambda name=name: c.tool("coal_session_replay", bundle=branches[name][0]))
            say(short(r))
            check("branch %s replay is identical" % name, r.startswith("session replay identical"), r)
    finally:
        c.close()
    say("")
    say("demo: %s" % ("FAILED (%d checks)" % len(failed) if failed else "all checks passed"))
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
