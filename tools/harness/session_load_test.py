#!/usr/bin/env python3
"""Recorded sessions replay when the host is busy: COUNT short sessions (four execs each), every one recorded and replayed.

    under_load.py --burners 3 -- session_load_test.py --build-dir BUILD [--count 16]

Session.end() replays the recording and compares the console and the audit lines; a recording that does not replay raises.
Before the link moved to a pipe this failed 12 of 16 times with three busy-loop processes on two cores.
"""
import argparse
import os
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

from coal_gateway import recorder  # noqa: E402

STEPS = ("echo one", "cat /proc/uptime", "echo two > /tmp/x; cat /tmp/x", "seq 1 20 | wc -l")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--count", type=int, default=16)
    a = ap.parse_args()
    bad = 0
    for i in range(a.count):
        d = tempfile.mkdtemp(prefix="session-load-")
        s = recorder.Session(a.build_dir, dest=d)
        try:
            s.start()
            for c in STEPS:
                s.run(c)
            s.end()
            print("ok session %d replays" % (i + 1), flush=True)
            shutil.rmtree(d, ignore_errors=True)
        except Exception as e:                  # noqa: BLE001
            bad += 1
            print("FAIL session %d: %s (kept %s)" % (i + 1, str(e)[:200], d), flush=True)
            s._abort()
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
