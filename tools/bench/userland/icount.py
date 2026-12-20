#!/usr/bin/env python3
"""Guest instructions of agent-style commands on Coal, per userland image: deterministic numbers under TCG.

    icount.py --kernel KERNEL.BIN --image NAME=DISK.IMG [--image NAME=DISK.IMG ...] [--only W,W] [--json FILE]

Every guest runs as the test kit runs it (TCG, one CPU, -icount shift=6,sleep=off; tools/testkit/testkit/qemu.py,
which also takes the host's admission slot). A workload's cost is its script's guest instructions minus those of its
base script, so boot, the shell's start and init's sync cancel out; the flush thread is off (coal.flush=0, as
tools/bench/kbench.py does). The images can be Coal's own disk (sh + coalbox) and the agentbench distro image (Coal
base + Ubuntu userland): the same script then runs coalbox applets or GNU programs found first on PATH.
A workload whose script fails on an image is reported as FAIL with the end of its output. Standard library only.
"""
import argparse
import json
import os
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(REPO / "tools" / "testkit"))
from testkit import qemu  # noqa: E402

T = "/root/R/t"
CREATE = ('mkdir -p %s && cd %s && i=0; while [ $i -lt 200 ]; do mkdir d$i; j=0; while [ $j -lt 10 ]; do '
          'echo "file $i $j line one" > d$i/f$j.txt; echo "second line of $i $j" >> d$i/f$j.txt; '
          '[ $j -eq 3 ] && [ $((i %% 10)) -eq 0 ] && echo NEEDLE >> d$i/f$j.txt; j=$((j+1)); done; i=$((i+1)); done\n'
          % (T, T))
LOOP = "i=0; while [ $i -lt 100 ]; do %s; i=$((i+1)); done\n"
CHECK = '[ "$(%s)" = "%s" ] || { echo "WRONG: %s"; exit 1; }\n'

# name: (script, base, what)
WORKLOADS = {
    "loop100": (LOOP % ":", None, "a shell loop of 100 builtins (base of the per-command rows)"),
    "start_basename_x100": (LOOP % "basename /a/b > /dev/null", "loop100", "100 runs of basename: fork, exec, start, exit"),
    "start_cat_x100": (LOOP % "cat /dev/null", "loop100", "100 runs of cat on an empty file"),
    "create": (CREATE, None, "2000 small files in 200 directories (base of the tree rows)"),
    "grep_rl": (CREATE + "cd %s && " % T + CHECK % ("grep -rl NEEDLE . | wc -l", "20", "grep -rl"), "create",
                "grep -rl NEEDLE over the 2000 files, counted"),
    "grep_rn_include": (CREATE + "cd %s && " % T + CHECK % ("grep -rn --include='*.txt' NEEDLE . | wc -l", "20", "grep -rn --include"),
                        "create", "grep -rn --include='*.txt' over the 2000 files"),
    "grep_rE_ctx": (CREATE + "cd %s && " % T + CHECK % ("grep -rE -C1 'NEEDLE|line of 7 ' . | wc -l", "89", "grep -rE -C1"),
                    "create", "grep -rE -C1 with an alternation over the 2000 files"),
    "find_name_xargs_cat": (CREATE + "cd %s && " % T + CHECK % ("find . -name 'f3.txt' | sort | xargs cat | wc -l", "420", "find|xargs cat"),
                            "create", "find -name | sort | xargs cat | wc -l"),
    "sed_inplace": (CREATE + "cd %s && grep -rl NEEDLE . | xargs sed -i 's/NEEDLE/FOUND/' && " % T
                    + CHECK % ("grep -rl FOUND . | wc -l", "20", "sed -i"), "create", "grep -rl | xargs sed -i over 20 files"),
    "ls_lAR": (CREATE + "cd %s && " % T + CHECK % ("ls -lAR . | grep -c '^-'", "2000", "ls -lAR"), "create", "ls -lAR . over 2200 entries"),
    "tar_czf_xzf": (CREATE + "cd /root/R && tar -czf t.tgz t && mkdir u && cd u && tar -xzf ../t.tgz && "
                    + CHECK % ("find t -type f | wc -l", "2000", "tar"), "create", "tar -czf then tar -xzf of the 2000 files"),
    "sha256_tree": (CREATE + "cd %s && " % T + CHECK % ("find . -type f | sort | xargs sha256sum | wc -l", "2000", "sha256sum"),
                    "create", "find | sort | xargs sha256sum over the 2000 files"),
}


def run(kernel, disk, name):
    script, _, _ = WORKLOADS[name]
    spec = qemu.GuestSpec(argv=["/bin/sh", "/w.sh"], memory_mb=256, budget_s=3000, files={"/w.sh": script.encode()},
                          cmdline=["coal.flush=0"])
    r = qemu.run_guest(spec, kernel, disk, 1)
    if r.verdict != "PASS":
        return None, "%s %s: %s" % (r.verdict, r.detail, r.serial[-600:].replace("\n", " | "))
    return r.guest_ns >> r.shift, ""


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--image", action="append", required=True, help="NAME=DISK.IMG")
    ap.add_argument("--only")
    ap.add_argument("--json")
    a = ap.parse_args()
    images = dict(x.split("=", 1) for x in a.image)
    names = a.only.split(",") if a.only else list(WORKLOADS)
    need = set(names)
    for n in list(names):
        b = WORKLOADS[n][1]
        while b:
            need.add(b)
            b = WORKLOADS[b][1]
    order = [n for n in WORKLOADS if n in need]
    res = {}
    for img, disk in images.items():
        res[img] = {}
        for n in order:
            insn, err = run(a.kernel, disk, n)
            res[img][n] = {"insn": insn, "error": err}
            print("%-10s %-22s %s" % (img, n, insn if insn is not None else "FAIL " + err[:300]), flush=True)
    print("\n| workload | what | " + " | ".join(images) + " |")
    print("|---|---|" + "---:|" * len(images))
    for n in names:
        script, base, what = WORKLOADS[n]
        cells = []
        for img in images:
            v = res[img][n]["insn"]
            bv = res[img][base]["insn"] if base else 0
            if v is None or (base and bv is None):
                cells.append("FAIL")
            else:
                d = v - bv
                if n.startswith("start_"):
                    cells.append("%.0f k/run" % (d / 100 / 1000))
                else:
                    cells.append("%.1f M" % (d / 1e6))
        print("| %s | %s | %s |" % (n, what, " | ".join(cells)))
    if a.json:
        with open(a.json, "w") as f:
            json.dump({"schema": "userland-icount/1", "kernel": a.kernel, "images": images, "results": res}, f, indent=1)


if __name__ == "__main__":
    main()
