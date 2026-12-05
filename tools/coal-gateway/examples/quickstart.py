#!/usr/bin/env python3
"""Boots Coal in QEMU through the MCP server on stdio, runs one command in it, shuts the VM down.

    python3 tools/coal-gateway/examples/quickstart.py [--build-dir DIR]

This is what an MCP client does, written out: initialize, then tools/call for coal_boot, coal_run and coal_shutdown.
The kit runs it as `smoke/quickstart`, so the README command stays true."""
import argparse
import json
import os
import subprocess
import sys

SERVER = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "coal-mcp", "server.py")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default=None, help="CMake build directory (default: build/coal-mcp in the repository)")
    a = ap.parse_args()
    cmd = [sys.executable, SERVER] + (["--build-dir", a.build_dir] if a.build_dir else [])
    p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
    n = 0

    def rpc(method, params):
        nonlocal n
        n += 1
        p.stdin.write(json.dumps({"jsonrpc": "2.0", "id": n, "method": method, "params": params}) + "\n")
        p.stdin.flush()
        while True:
            msg = json.loads(p.stdout.readline())
            if msg.get("id") == n:
                return msg["result"]

    def tool(name, **args):
        r = rpc("tools/call", {"name": name, "arguments": args})
        text = r["content"][0]["text"]
        if r["isError"]:
            raise SystemExit("%s failed: %s" % (name, text))
        return text

    rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "quickstart", "version": "1"}})
    try:
        print(tool("coal_boot"))
        out = tool("coal_run", command="uname -a; echo hello from the guest")
        print(out)
        if "x86_64" not in out or "hello from the guest" not in out:
            raise SystemExit("unexpected output")
    finally:
        try:
            tool("coal_shutdown")
        except SystemExit:
            pass
        p.stdin.close()
        p.wait(timeout=30)


if __name__ == "__main__":
    main()
