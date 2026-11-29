#!/usr/bin/env python3
"""Stress for the guest upload path (machine.put_tree): boots one guest and uploads a directory tree again and again,
checking every file by size. Any failure raises UploadError with the evidence; nothing is retried.

    upload_stress.py DIR [--rounds N] [--build-dir COALBUILD]
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from machine import GatewayMachine, slot  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("dir")
    ap.add_argument("--rounds", type=int, default=20)
    ap.add_argument("--build-dir", default=os.environ.get("COAL_BUILD_DIR", "/tmp/difftest-coal"))
    a = ap.parse_args()
    rel = sorted(os.path.relpath(os.path.join(r, f), a.dir) for r, _, fs in os.walk(a.dir) for f in fs)
    print("%d files, %d rounds" % (len(rel), a.rounds), file=sys.stderr)
    with slot():
        m = GatewayMachine(a.build_dir)
        try:
            for i in range(a.rounds):
                m.run("rm -rf /tmp/up; mkdir -p /tmp/up")
                m.put_tree(a.dir, "/tmp/up", rel)
                n = m.run("find /tmp/up -type f | wc -l")["stdout"].strip()
                print("round %d: %s files in the guest" % (i + 1, n), file=sys.stderr, flush=True)
        finally:
            m.close()


if __name__ == "__main__":
    main()
