#!/usr/bin/env python3
"""Runs conformance cases twice on this Linux host: once with the GNU tools, once with Coal's coalbox applets first
in PATH, and compares stdout and exit status with each other and with the case's expectation.

    gnu_vs_coalbox.py --coalbox BUILD/coalbox.elf [--category agent] [--verbose] [--keep]

coalbox is a static Linux-ABI binary, so it runs natively here: this checks the applets' output against GNU's
without booting Coal (the guest `conformance/<category>` tests then run the same cases under Coal's own sh and
kernel). Both runs use the host's /bin/sh, so only the applets differ. A case "passes" for a side when its stdout
and status equal the expectation written in the case file; the expectation was written from GNU's output, and the
GNU run re-checks it. Standard library only.
"""
import argparse
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from run import CASES, load_cases, CASE_TIMEOUT_MS  # noqa: E402

GNU_PATH = "/usr/bin:/bin"


def applets(coalbox):
    out = subprocess.run(["coalbox"], executable=coalbox, capture_output=True, text=True).stdout
    return out.split("applets:", 1)[1].split()


def run_case(case, path, tmp):
    work = tempfile.mkdtemp(dir=tmp)
    try:
        r = subprocess.run(["/bin/sh", "-c", case.script], cwd=work, stdin=subprocess.DEVNULL, capture_output=True,
                           timeout=CASE_TIMEOUT_MS / 1000, env={"PATH": path, "LC_ALL": "C", "HOME": work, "TZ": "UTC"})
        return r.returncode, r.stdout.decode("utf-8", "replace"), r.stderr.decode("utf-8", "replace")
    except subprocess.TimeoutExpired:
        return None, "timed out", ""
    finally:
        shutil.rmtree(work, ignore_errors=True)


def fill(category):
    """Writes each case's expectation from what the GNU tools print. Cases keep their order and scripts."""
    path = CASES / ("%s.txt" % category)
    tmp = tempfile.mkdtemp(prefix="gnu-fill-")
    try:
        out = []
        for c in load_cases(CASES, category):
            code, stdout, _ = run_case(c, GNU_PATH, tmp)
            if code is None:
                print("timed out on GNU: %s" % c.name, file=sys.stderr)
                return 1
            if "\n== " in "\n" + stdout:
                print("case %s: GNU output contains a line the case format cannot hold" % c.name, file=sys.stderr)
                return 1
            if stdout and not stdout.endswith("\n"):
                print("case %s: GNU output does not end in a newline; add one in the script" % c.name, file=sys.stderr)
                return 1
            out.append("== %s\n%s--%s\n%s" % (c.name, c.script, " %d" % code if code else "", stdout))
        path.write_text("".join(out))
        return 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--coalbox", required=True)
    ap.add_argument("--category", default="agent")
    ap.add_argument("--only", help="run only cases whose name contains this")
    ap.add_argument("--verbose", action="store_true")
    ap.add_argument("--fill", action="store_true",
                    help="rewrite the category's expectations from GNU's output (review the diff before committing)")
    a = ap.parse_args()
    if a.fill:
        return fill(a.category)
    tmp = tempfile.mkdtemp(prefix="gnu-vs-coalbox-")
    try:
        bindir = os.path.join(tmp, "bin")
        os.mkdir(bindir)
        box = os.path.abspath(a.coalbox)
        for name in applets(box):
            if name == "[":
                continue
            os.symlink(box, os.path.join(bindir, name))
        coal_path = bindir + ":" + GNU_PATH
        cases = [c for c in load_cases(CASES, a.category) if not a.only or a.only in c.name]
        rows, bad = [], 0
        for c in cases:
            g = run_case(c, GNU_PATH, tmp)
            k = run_case(c, coal_path, tmp)
            gok = g[0] == c.exit_code and g[1] == c.stdout
            kok = k[0] == c.exit_code and k[1] == c.stdout
            rows.append((c.name, gok, kok))
            if not (gok and kok):
                bad += 1
                print("%-40s gnu=%s coalbox=%s" % (c.name, "ok" if gok else "FAIL", "ok" if kok else "FAIL"))
                if a.verbose:
                    for side, res in (("gnu", g), ("coalbox", k)):
                        if res[0] != c.exit_code or res[1] != c.stdout:
                            print("  [%s] exit %s (want %d)\n  stdout: %r\n  want:   %r\n  stderr: %r" %
                                  (side, res[0], c.exit_code, res[1][:600], c.stdout[:600], res[2][:300]))
        print("%d cases: gnu %d ok, coalbox %d ok" % (len(rows), sum(r[1] for r in rows), sum(r[2] for r in rows)))
        return 1 if bad else 0
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
