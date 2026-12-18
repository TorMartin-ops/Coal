#!/usr/bin/env python3
"""Kernel benchmark set at 1 CPU, in guest time: numbers that do not depend on host load.

    kbench.py [--build-dir DIR] [--no-build] [--distro] [--json FILE] [--baseline FILE] [--reps N]

Every guest runs the way the test kit runs it: TCG, one CPU, -icount shift=6,sleep=off (each guest instruction
is 64 ns of guest time; idle time is skipped). Guest time is then an instruction count: "insn" is guest ns / 64,
an upper bound that includes the time the guest waited for a device with its clock warped forward.

  boot      guest ms from kernel entry to "starting /sbin/init", and to the end of /usr/bin/hello (init's test
            mode, no network): boot to the first program
  micro     coalbench (rdtsc inside the guest): null syscall (getpid), fork+exit+wait, fork+exec+wait of a static
            program, page fault on a fresh page, pipe ping-pong between two processes, file read and write on
            tmpfs and on ext2
  files     the shell loops of workloads.py on the ext2 root (2000 small files in 200 directories made by one loop,
            a line appended to each, find over the tree), in guest instructions: each is the run of the script
            minus the run of its base script, so boot and the start of the shell are not counted; the flush thread
            is off (coal.flush=0), the one sync is init's before power-off
  distro    (--distro) the distro/git workload of the kit (real git: init, add, commit, status, log, diff), its guest ms

The numbers are recorded, never asserted. --baseline prints the change against an earlier --json file.
Standard library only.
"""
import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / "tools" / "testkit"))
sys.path.insert(0, str(REPO / "tools" / "bench"))
from testkit import build as kbuild, qemu  # noqa: E402
import workloads  # noqa: E402

NS_PER_INSN = 1 << qemu.DEFAULT_SHIFT
MICRO = ["null_syscall", "fork_exit_wait", "fork_exec_wait", "page_fault", "ctx_2", "pipe_rw_1b", "mmap_munmap_1m",
         "file_write_8m_nosync", "file_read_8m", "file_write_8m_nosync_ext2", "file_read_8m_ext2", "memcpy_bw"]
KLOG = re.compile(r"^\[\s*(\d+)\.(\d{3})\] \[\w+\s*\] ([\w-]+): (.*)$", re.M)


def guest(build, argv, budget=600, memory=128, files=None, cmdline=()):
    spec = qemu.GuestSpec(argv=argv, memory_mb=memory, budget_s=budget, files=files or {}, cmdline=list(cmdline))
    r = qemu.run_guest(spec, os.path.join(build, "kernel.bin"), os.path.join(build, "disk.pristine.img"), 1)
    if r.verdict != "PASS":
        raise RuntimeError("%s: %s %s\n%s" % (" ".join(argv), r.verdict, r.detail, r.serial[-3000:]))
    return r


def boot(build):
    r = guest(build, ["/usr/bin/hello"])
    init_ms = next((int(s) * 1000 + int(ms) for s, ms, _, msg in KLOG.findall(r.serial) if "starting /sbin/init" in msg), None)
    return {"boot_init_ms": init_ms, "boot_hello_ms": round(r.guest_ns / 1e6, 3)}


def micro(build, reps):
    r = guest(build, ["/usr/bin/coalbench", "-j", "-n", str(reps)] + MICRO, budget=1200)
    text = r.serial[r.serial.index('{"tool"'):]
    data = json.loads(text[:text.rindex("]}") + 2])
    out = {}
    for t in data["tests"]:
        if t["value"] is None:
            continue
        out[t["name"]] = {"unit": t["unit"], "value": t["value"], "p10": t["p10"], "p90": t["p90"]}
        if t["unit"] == "ns":
            out[t["name"]]["insn"] = round(t["value"] / NS_PER_INSN)
    return out


def files(build):
    # No flush thread: at 64 ns per instruction its 5 s ticks fall into these loops many times, and where they fall
    # moves the difference of two runs by millions of instructions. The sync before power-off is in every run.
    ns = {n: guest(build, ["/bin/sh", "/w.sh"], budget=1200, files={"/w.sh": workloads.SCRIPTS[n].encode()},
                   cmdline=["coal.flush=0"]).guest_ns for n in workloads.ORDER}
    return {n: (ns[n] - ns[workloads.BASE[n]]) // NS_PER_INSN for n in workloads.ORDER if workloads.BASE[n]}


def distro(build):
    with tempfile.TemporaryDirectory() as d:
        js = os.path.join(d, "r.json")
        subprocess.run([str(REPO / "tools" / "testkit" / "coaltest"), "distro/git", "--build-dir", build, "--no-build",
                        "--no-repro", "--out", os.path.join(d, "out"), "--json", js], stdout=subprocess.DEVNULL)
        res = json.load(open(js))
    t = next(t for t in res["tests"] if t["id"] == "distro/git")
    if t["verdict"] != "PASS":
        raise RuntimeError("distro/git: %s %s" % (t["verdict"], t.get("detail")))
    return {"distro_git_ms": t["guest_ms"]}


def flat(res):
    """name -> (value, unit, lower is better)"""
    m = {k: (v, "guest ms", True) for k, v in res["boot"].items()}
    m.update({k: (v, "guest ms", True) for k, v in res.get("distro", {}).items()})
    m.update({k: (v, "insn", True) for k, v in res.get("files", {}).items()})
    for k, v in res["micro"].items():
        m[k] = (v["value"], v["unit"], v["unit"] == "ns")
    return m


def table(res, base=None):
    cur = flat(res)
    old = flat(base) if base else {}
    lines = ["| metric | unit | value | insn |" + (" baseline | change |" if base else ""),
             "| --- | --- | ---: | ---: |" + (" ---: | ---: |" if base else "")]
    for k, (v, unit, lower) in cur.items():
        insn = res["micro"].get(k, {}).get("insn", v if unit == "insn" else "")
        row = "| %s | %s | %s | %s |" % (k, unit, v, insn)
        if base:
            if k in old and old[k][0]:
                ratio = old[k][0] / v if lower else v / old[k][0]
                row += " %s | %.2fx |" % (old[k][0], ratio)
            else:
                row += " - | - |"
        lines.append(row)
    return "\n".join(lines)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--build-dir", default=str(REPO / "build" / "kbench"))
    ap.add_argument("--no-build", action="store_true")
    ap.add_argument("--distro", action="store_true", help="also run the distro/git workload (a few minutes)")
    ap.add_argument("--reps", type=int, default=7, help="coalbench samples per test")
    ap.add_argument("--json", help="write the results here")
    ap.add_argument("--baseline", help="an earlier --json file to compare with")
    a = ap.parse_args()
    build = os.path.abspath(a.build_dir)
    if not a.no_build:
        kbuild.build(str(REPO), build, os.path.join(build + ".log"))
    sha = subprocess.run(["git", "-C", str(REPO), "rev-parse", "--short=12", "HEAD"], capture_output=True, text=True).stdout.strip()
    res = {"git": sha, "icount_shift": qemu.DEFAULT_SHIFT, "boot": boot(build), "micro": micro(build, a.reps),
           "files": files(build)}
    if a.distro:
        res["distro"] = distro(build)
    if a.json:
        with open(a.json, "w") as f:
            json.dump(res, f, indent=1)
    base = json.load(open(a.baseline)) if a.baseline else None
    print("kbench %s (guest time, icount shift %d: insn = guest ns / %d)" % (sha, qemu.DEFAULT_SHIFT, NS_PER_INSN))
    print(table(res, base))


if __name__ == "__main__":
    main()
