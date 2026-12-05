#!/usr/bin/env python3
"""Runs a command while busy-loop processes compete for the host CPUs.

    under_load.py [--burners N] [--repeat K] -- COMMAND ...

The burners run at nice 19; N defaults to 3 on a 2-core host (more runnable processes than cores is what matters). The command
runs K times and every run must exit 0. Recorded sessions are timing sensitive in QEMU, not in the guest: a recording that does
not replay under load means a host-time dependent event reached the guest (see docs/agent-vm/replay.md, "host load").
"""
import argparse
import os
import signal
import subprocess
import sys


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--burners", type=int, default=3)
    ap.add_argument("--repeat", type=int, default=1)
    ap.add_argument("cmd", nargs=argparse.REMAINDER)
    a = ap.parse_args()
    cmd = a.cmd[1:] if a.cmd[:1] == ["--"] else a.cmd
    if not cmd:
        ap.error("no command")
    burners = [subprocess.Popen(["nice", "-n", "19", sys.executable, "-c", "while True: pass"], stdin=subprocess.DEVNULL)
               for _ in range(a.burners)]
    bad = 0
    try:
        for i in range(a.repeat):
            rc = subprocess.run(cmd).returncode
            print("under_load run %d/%d (%d burners): %s" % (i + 1, a.repeat, a.burners, "ok" if rc == 0 else "exit %d" % rc), flush=True)
            bad += rc != 0
    finally:
        for b in burners:
            b.send_signal(signal.SIGKILL)
            b.wait()
    print("ok under_load: %d of %d runs passed" % (a.repeat - bad, a.repeat) if not bad else "FAIL under_load: %d of %d runs failed" % (bad, a.repeat))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
