#!/usr/bin/env python3
"""The result of a guest run comes from init, not from the program under test, which writes to the same serial port.

    result_line_test.py --build-dir BUILD

Boots tools/testkit/guest/fake_result.c twice: it prints result lines that say exit=0, then ends with status 1 or switches the
machine off. Neither may count as a pass. Lines "ok <name>" are what the testkit counts.
"""
import argparse
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "testkit"))
from testkit import qemu, threads_suites  # noqa: E402

failures = []


def check(name, cond, detail=""):
    print("%s %s%s" % ("ok" if cond else "FAIL", name, "" if cond else " " + detail), flush=True)
    if not cond:
        failures.append(name)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    prog = {"/fake_result": threads_suites._build("fake_result", "musl")}
    for argv, verdict, what in ((["/fake_result"], ("FAIL", 1), "ends with status 1"), (["/fake_result", "off"], ("CRASH", None), "switches the machine off")):
        r = qemu.run_guest(qemu.GuestSpec(argv=argv, files=prog), os.path.join(a.build_dir, "kernel.bin"), os.path.join(a.build_dir, "disk.pristine.img"), 1)
        check("a program that prints exit=0 and %s is a %s" % (what, verdict[0]), (r.verdict, r.exit_code) == verdict, "%s %s (%s)" % (r.verdict, r.exit_code, r.detail))
        said = [line for line in r.serial.replace("\r", "").splitlines() if line.startswith("fake_result: ")]
        check("it found no way to the key", len(said) == 6 and all(line.endswith(": kept") for line in said), "\n".join(said))
    print("result_line_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
