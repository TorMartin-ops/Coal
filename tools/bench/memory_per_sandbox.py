#!/usr/bin/env python3
"""Host memory of idle Coal sandboxes, broken down by process and by mapping.

    python3 tools/bench/memory_per_sandbox.py                       # 1, 5 and 10 sandboxes, tables on stdout
    python3 tools/bench/memory_per_sandbox.py --counts 1,10,50 --timing 10 --json out.json --label after

Starts N sandboxes the way tools/bench/agentbench does (one MCP client, one `tools/coal-mcp/server.py` and one forkable VM each),
runs one command in each, lets them settle, and reads /proc/PID/smaps of every process that belongs to them. Python standard
library only. Needs the images of a Coal build (kernel.bin, kernel.iso, disk.img): --images, else $COAL_BUILD_DIR, else what the
agentbench kit unpacked in /tmp, else build/coal-mcp of this repository.

Which processes belong: those that carry this run's marker in their environment or command line, and their descendants. So the
server of a shared gateway (COAL_GATEWAY_SHARED=1), which is not a child of any client, and the QEMUs below it are counted.

What is counted, so that nothing is counted twice:
  process memory  Pss without tmpfs pages (Pss_Shmem), summed over the processes. A page shared by n processes counts 1/n in each.
  tmpfs           the blocks of the files in the sandboxes' work directories on /dev/shm: guest RAM files and disk overlays.
This is what the density.* rows of agentbench add up, except that they look only at the gateway and its child processes. Kernel
memory (page tables, KVM's own structures, socket buffers) is in neither; the MemAvailable line shows the host's own view of all of it.

Under software emulation (TCG) QEMU also holds a translation buffer (the "TCG code buffer" row) and larger CPU structures; under KVM
the buffer does not exist. The "without TCG code buffer" total is the one to compare with a KVM host.
"""
import argparse
import collections
import json
import os
import re
import select
import shutil
import statistics
import subprocess
import sys
import tempfile
import threading
import time

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
MARK = "COAL_MEMPROBE"
SHM = "/dev/shm/"
FIELDS = ("Rss", "Pss", "Pss_Shmem", "Private_Clean", "Private_Dirty", "Shared_Clean", "Shared_Dirty", "Anonymous", "AnonHugePages")
MAP_LINE = re.compile(r"^([0-9a-f]+)-([0-9a-f]+) (\S{4}) (\S+) \S+ (\d+)\s*(.*)$")


# --- reading /proc ------------------------------------------------------------------------------------------------------
def parse_smaps(lines):
    """[{start, end, perms, path, Rss, Pss, ...}] in kB from the lines of /proc/PID/smaps."""
    out, cur = [], None
    for line in lines:
        m = MAP_LINE.match(line)
        if m:
            cur = dict.fromkeys(FIELDS, 0)
            cur.update(start=int(m.group(1), 16), end=int(m.group(2), 16), perms=m.group(3), path=m.group(6).strip())
            out.append(cur)
        elif cur is not None:
            key, _, val = line.partition(":")
            if key in FIELDS:
                cur[key] = int(val.split()[0])
    for m in out:                                   # smaps has no Pss_Shmem (only smaps_rollup does): on tmpfs, all but the private copies
        if m["path"].startswith((SHM, "/memfd:", "/SYSV")) or m["path"].startswith("/dev/zero"):
            m["Pss_Shmem"] = max(0, m["Pss"] - m["Anonymous"])
    return out


def read_text(path):
    try:
        with open(path, errors="replace") as f:
            return f.read()
    except OSError:
        return ""


def thread_stack_pointers(pid):
    """The stack pointer of every thread that is blocked in a system call (/proc/PID/task/TID/syscall)."""
    out = []
    try:
        tids = os.listdir("/proc/%d/task" % pid)
    except OSError:
        return out
    for tid in tids:
        w = read_text("/proc/%d/task/%s/syscall" % (pid, tid)).split()
        if len(w) >= 2 and w[-2].startswith("0x"):
            out.append(int(w[-2], 16))
    return out


def classify(m, exe, kind, stacks):
    """The group a mapping belongs to. kind is "vmm" or "gateway"."""
    path, anon = m["path"], not m["path"] or m["path"].startswith("[anon")
    if path == "[heap]":
        return "heap"
    if path == "[stack]" or any(m["start"] <= sp < m["end"] for sp in stacks):
        return "thread stacks"
    if path.startswith("["):
        return "other"
    if re.search(r"/ram(-[^/]*)?( \(deleted\))?$", path) and (path.startswith(SHM) or m["end"] - m["start"] >= 16 << 20):
        return "guest RAM"
    if anon and kind == "vmm" and m["perms"].startswith("rwx"):
        return "TCG code buffer"
    if anon:
        return "other anonymous (malloc arenas, mmap)"
    if path == exe:
        return "program file, relocated or written" if m["Anonymous"] else "program file"
    return "libraries, relocated or written" if m["Anonymous"] else "libraries and other files"


def process_memory(pid):
    """{"name", "kind", "groups": {group: {field: kB}}, "total": {field: kB}, "page_tables", "threads"} or None when it is gone."""
    text = read_text("/proc/%d/smaps" % pid)
    if not text:
        return None
    try:
        exe = os.readlink("/proc/%d/exe" % pid)
    except OSError:
        exe = "?"
    base = os.path.basename(exe)
    kind = "vmm" if base.startswith(("qemu-system", "firecracker", "cloud-hyp")) else "gateway"
    stacks = thread_stack_pointers(pid)
    groups = {}
    total = dict.fromkeys(FIELDS, 0)
    for m in parse_smaps(text.splitlines()):
        g = groups.setdefault(classify(m, exe, kind, stacks), dict.fromkeys(FIELDS, 0))
        for f in FIELDS:
            g[f] += m[f]
            total[f] += m[f]
    status = dict(l.split(":", 1) for l in read_text("/proc/%d/status" % pid).splitlines() if ":" in l)
    rollup = parse_rollup(read_text("/proc/%d/smaps_rollup" % pid))
    return {"pid": pid, "name": base, "kind": kind, "groups": groups, "total": total, "rollup": rollup,
            "page_tables": int(status.get("VmPTE", "0 kB").split()[0]), "threads": int(status.get("Threads", "0"))}


def parse_rollup(text):
    out = {}
    for line in text.splitlines()[1:]:
        k, _, v = line.partition(":")
        if k in FIELDS:
            out[k] = int(v.split()[0])
    return out


def marked_processes(token):
    """The processes with the token in their environment or arguments, and everything below them."""
    want, parent, out = token.encode(), {}, set()
    for name in os.listdir("/proc"):
        if name.isdigit() and int(name) != os.getpid():
            try:
                with open("/proc/%s/stat" % name) as f:
                    parent[int(name)] = int(f.read().rsplit(")", 1)[1].split()[1])
                for what in ("environ", "cmdline"):
                    with open("/proc/%s/%s" % (name, what), "rb") as f:
                        if want in f.read():
                            out.add(int(name))
            except (OSError, IndexError):
                pass
    grew = True
    while grew:
        more = {p for p, up in parent.items() if up in out} - out
        out |= more
        grew = bool(more)
    return sorted(out)


def tmpfs_kb(pids):
    """{"guest RAM file": kB, "disk overlay and other files": kB}: the blocks of the files in the VMs' work directories on tmpfs."""
    out = {"guest RAM file": 0, "disk overlay and other files": 0}
    dirs = set()
    for pid in pids:
        args = read_text("/proc/%d/cmdline" % pid).split("\0")
        for a in args:
            for p in re.findall(r"%scoal-[^/,]+" % SHM, a):
                dirs.add(p)
    seen = set()
    for d in dirs:
        for top, _, names in os.walk(d):
            for n in names:
                try:
                    st = os.lstat(os.path.join(top, n))
                except OSError:
                    continue
                if (st.st_dev, st.st_ino) not in seen:
                    seen.add((st.st_dev, st.st_ino))
                    out["guest RAM file" if re.match(r"ram(-|$)", n) else "disk overlay and other files"] += st.st_blocks // 2
    return out


def mem_available_kb():
    m = re.search(r"MemAvailable:\s+(\d+)", read_text("/proc/meminfo"))
    return int(m.group(1)) if m else 0


# --- sandboxes ----------------------------------------------------------------------------------------------------------
class Mcp:
    """A minimal MCP client on the gateway's stdio."""

    def __init__(self, argv, env, errfile):
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=errfile, env=env)
        self.buf, self.id = b"", 0

    def start(self):
        self.call("initialize", {"protocolVersion": "2025-06-18", "capabilities": {},
                                 "clientInfo": {"name": "memory_per_sandbox", "version": "1"}}, 60)
        self.send({"jsonrpc": "2.0", "method": "notifications/initialized"})

    def send(self, msg):
        self.p.stdin.write(json.dumps(msg).encode() + b"\n")
        self.p.stdin.flush()

    def call(self, method, params, timeout):
        self.id += 1
        self.send({"jsonrpc": "2.0", "id": self.id, "method": method, "params": params})
        end = time.monotonic() + timeout
        while True:
            while b"\n" in self.buf:
                line, self.buf = self.buf.split(b"\n", 1)
                msg = json.loads(line) if line.strip() else {}
                if msg.get("id") == self.id:
                    if "error" in msg:
                        raise RuntimeError("%s: %s" % (method, msg["error"]))
                    return msg["result"]
            left = end - time.monotonic()
            if left <= 0 or not select.select([self.p.stdout], [], [], left)[0]:
                raise RuntimeError("no answer to %s within %d s" % (method, timeout))
            d = os.read(self.p.stdout.fileno(), 1 << 20)
            if not d:
                raise RuntimeError("the gateway closed its output")
            self.buf += d

    def tool(self, name, timeout=180, **args):
        r = self.call("tools/call", {"name": name, "arguments": args}, timeout)
        text = "\n".join(c.get("text", "") for c in r.get("content", []))
        if r.get("isError"):
            raise RuntimeError("%s: %s" % (name, text[-1500:]))
        return text, r.get("structuredContent") or {}


class Sandbox:
    def __init__(self, o, token):
        self.o, self.mcp = o, None
        self.dir = tempfile.mkdtemp(prefix="coal-memprobe-", dir=o.scratch)
        build = os.path.join(self.dir, "build")
        os.mkdir(build)
        for n in ("kernel.bin", "kernel.iso", "disk.img"):
            os.symlink(os.path.join(o.images, n), os.path.join(build, n))
        self.env = dict(os.environ, COAL_PREBUILT="1", COAL_BUILD_DIR=build, COAL_HOST_ROOTS=self.dir, COAL_TESTKIT_SLOT_HELD="0",
                        COAL_MEMORY_MB=str(o.memory), **{MARK: token})
        for k in ("COAL_VIRTIO", "COAL_FORKABLE"):
            self.env.pop(k, None)
        if o.accel:
            self.env["COAL_ACCEL"] = o.accel
        self.env.update(COAL_GATEWAY_SHARED_DIR=os.path.join(o.scratch, "coal-memprobe-shared-" + token), COAL_GATEWAY_SHARED_IDLE_S="3")
        self.env.update(kv.split("=", 1) for kv in o.env)

    def start(self):
        self.err = open(os.path.join(self.dir, "stderr"), "wb")
        self.mcp = Mcp([sys.executable, self.o.server, "--log-dir", os.path.join(self.dir, "runs")], self.env, self.err)
        self.mcp.start()
        self.boot_text, _ = self.mcp.tool("coal_boot", forkable=True, timeout_s=120)
        self.check()

    def check(self, **ws):
        _, d = self.mcp.tool("coal_run", command="echo ready-$((6*7))", **ws)
        if d.get("exit_code") != 0 or (d.get("stdout") or {}).get("text", "").strip() != "ready-42":
            raise RuntimeError("the sandbox answered %r" % (d,))

    def stop(self):
        if self.mcp:
            try:
                self.mcp.tool("coal_shutdown", timeout=30)
            except (RuntimeError, OSError):
                pass
            try:
                self.mcp.p.stdin.close()
            except OSError:
                pass
            try:
                self.mcp.p.wait(20)
            except subprocess.TimeoutExpired:
                self.mcp.p.kill()
                self.mcp.p.wait()
            self.mcp.p.stdout.close()
            self.err.close()
            self.mcp = None
        shutil.rmtree(self.dir, ignore_errors=True)


def in_threads(items, fn):
    errs = []

    def one(x):
        try:
            fn(x)
        except Exception as e:                      # noqa: BLE001 - reported below
            errs.append(e)
    ts = [threading.Thread(target=one, args=(x,)) for x in items]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    if errs:
        raise errs[0]


def hold(o):
    """Wait while the pause file exists; the admission slot (on a host with the test kit) is given back meanwhile."""
    if o.slot is not None and o.pause_file and os.path.exists(o.pause_file):
        o.slot.release()
        o.slot = None
    while o.pause_file and os.path.exists(o.pause_file):
        time.sleep(3)
    if o.slot is None and o.slots:
        o.slot = o.slots.acquire("memory_per_sandbox")


# --- measuring ----------------------------------------------------------------------------------------------------------
def measure(o, n, token):
    hold(o)
    before = mem_available_kb()
    sbs = [Sandbox(o, token) for _ in range(1 if o.as_forks else n)]
    try:
        if o.as_forks:                              # one more VM is the template: it stays, and counts for all of them
            sbs[0].start()
            for k in sbs[0].mcp.tool("coal_fork", timeout=300, n=n)[1]["children"]:
                sbs[0].check(workspace_id=k)
        else:
            for i in range(0, n, o.parallel):
                in_threads(sbs[i:i + o.parallel], Sandbox.start)
        time.sleep(o.settle)
        pids = marked_processes(token)
        procs = [p for p in map(process_memory, pids) if p]
        files = tmpfs_kb(pids)
        after = mem_available_kb()
        cmd = next((read_text("/proc/%d/cmdline" % p["pid"]).replace("\0", " ") for p in procs if p["kind"] == "vmm"), "")
        return {"n": n, "processes": procs, "tmpfs": files, "mem_available_drop": before - after, "qemu_command": cmd}
    finally:
        in_threads(sbs, Sandbox.stop)
        end = time.monotonic() + 15                 # a helper shared by the gateways may take a moment to go
        while marked_processes(token) and time.monotonic() < end:
            time.sleep(0.2)
        shutil.rmtree(os.path.join(o.scratch, "coal-memprobe-shared-" + token), ignore_errors=True)


def summarise(r):
    """Per-sandbox MiB of one measurement: totals and {kind: {group: {field: MiB}}}."""
    n, per = r["n"], 1024.0 * r["n"]
    groups = collections.defaultdict(lambda: collections.defaultdict(lambda: dict.fromkeys(FIELDS, 0.0)))
    for p in r["processes"]:
        for g, v in p["groups"].items():
            for f in FIELDS:
                groups[p["kind"]][g][f] += v[f] / per
    pss = sum(p["total"]["Pss"] - p["total"]["Pss_Shmem"] for p in r["processes"]) / per
    files = sum(r["tmpfs"].values()) / per
    tcg = groups["vmm"]["TCG code buffer"]["Pss"] if "vmm" in groups else 0.0
    return {"n": n, "per_sandbox": pss + files, "all": (pss + files) * n, "without_tcg": pss + files - tcg,
            "tmpfs": {k: v / per for k, v in r["tmpfs"].items()},
            "groups": {k: {g: dict(v) for g, v in gs.items() if v["Rss"]} for k, gs in groups.items()},
            "page_tables": sum(p["page_tables"] for p in r["processes"]) / per,
            "host_drop": r["mem_available_drop"] / per}


def timing(o, runs, token):
    """Median, min and max in ms of start, one command, fork, discard and stop."""
    out = collections.defaultdict(list)

    def clock(name, fn):
        t = time.perf_counter()
        fn()
        out[name].append((time.perf_counter() - t) * 1000)
    for i in range(runs + 1):                       # the first round warms caches and is dropped
        hold(o)
        sb = Sandbox(o, token)
        try:
            clock("start until the first command answered", sb.start)
            for _ in range(20):
                clock("one command (echo)", sb.check)
            kids = []

            def fork(n):
                kids[:] = sb.mcp.tool("coal_fork", timeout=300, n=n)[1]["children"]
                for k in kids:
                    sb.check(workspace_id=k)
            if o.fork:
                clock("fork until the copy answered", lambda: fork(1))
                clock("discard the copy", lambda: sb.mcp.tool("coal_branch_abort"))
            if o.fork and o.fork_many:
                clock("%d forks until all answered" % o.fork_many, lambda: fork(o.fork_many))
                sb.mcp.tool("coal_branch_abort")
        finally:
            clock("stop", sb.stop)
        if i == 0:
            out.clear()
    return {k: {"median": statistics.median(v), "min": min(v), "max": max(v), "n": len(v)} for k, v in out.items()}


# --- output -------------------------------------------------------------------------------------------------------------
def table(rows, head):
    w = [max(len(str(r[i])) for r in [head] + rows) for i in range(len(head))]
    line = lambda r: "| " + " | ".join(str(c).ljust(w[i]) if i == 0 else str(c).rjust(w[i]) for i, c in enumerate(r)) + " |"   # noqa: E731
    return "\n".join([line(head), "|" + "|".join("-" * (x + 2) for x in w) + "|"] + [line(r) for r in rows])


def report(results, times, o):
    f1 = "{:.2f}".format
    print("\n## Host memory per idle sandbox, MiB\n")
    print(table([[s["n"], f1(s["per_sandbox"]), f1(s["without_tcg"]), f1(s["all"]), f1(s["page_tables"]), f1(s["host_drop"])] for s in results],
                ["sandboxes", "per sandbox", "without TCG code buffer", "all together", "page tables (extra)", "MemAvailable drop"]))
    if len(results) > 1:
        a, b = results[0], results[-1]
        if a["n"] != b["n"]:
            shared = (a["without_tcg"] - b["without_tcg"]) / (1.0 / a["n"] - 1.0 / b["n"])
            own = a["without_tcg"] - shared / a["n"]
            print("\nFit (without the TCG buffer): %.1f MiB for every sandbox + %.1f MiB once for all of them; that is %.1f MiB each at 50." % (
                own, shared, own + shared / 50))
    for s in results:
        print("\n## By mapping, %d sandbox%s, MiB per sandbox (Pss counts a shared page once over all its users)\n" % (s["n"], "" if s["n"] == 1 else "es"))
        rows = []
        for kind, title in (("vmm", "QEMU"), ("gateway", "gateway")):
            for g, v in sorted(s["groups"].get(kind, {}).items(), key=lambda x: -(x[1]["Pss"] - x[1]["Pss_Shmem"])):
                rows.append(["%s: %s" % (title, g), f1(v["Pss"] - v["Pss_Shmem"]), f1(v["Private_Dirty"]), f1(v["Private_Clean"]),
                             f1(v["Shared_Clean"] + v["Shared_Dirty"]), f1(v["AnonHugePages"])])
        for g, v in s["tmpfs"].items():
            rows.append(["tmpfs: " + g, f1(v), "", "", "", ""])
        print(table(rows, ["part", "Pss", "Private_Dirty", "Private_Clean", "Shared (Rss)", "huge pages"]))
    if times:
        print("\n## Times, ms\n")
        print(table([[k, f1(v["median"]), f1(v["min"]), f1(v["max"]), v["n"]] for k, v in times.items()], ["what", "median", "min", "max", "runs"]))


def per_process(r):
    rows = []
    for p in r["processes"]:
        t = p["rollup"] or p["total"]
        rows.append([p["name"], p["pid"], p["threads"]] + ["%.2f" % (t.get(f, 0) / 1024.0) for f in ("Pss", "Pss_Shmem", "Private_Dirty", "Private_Clean")]
                    + ["%.2f" % ((t.get("Shared_Clean", 0) + t.get("Shared_Dirty", 0)) / 1024.0)])
    print("\n## Processes (smaps_rollup), %d sandbox%s, MiB\n" % (r["n"], "" if r["n"] == 1 else "es"))
    print(table(rows, ["process", "pid", "threads", "Pss", "of it tmpfs", "Private_Dirty", "Private_Clean", "Shared"]))


def find_images(given):
    for d in (given, os.environ.get("COAL_BUILD_DIR"), "/tmp/agentbench-kit-%d/coal-distro" % os.getuid(), os.path.join(ROOT, "build", "coal-mcp")):
        if d and all(os.path.isfile(os.path.join(d, n)) for n in ("kernel.bin", "kernel.iso", "disk.img")):
            return os.path.abspath(d)
    raise SystemExit("no images: give --images DIR with kernel.bin, kernel.iso and disk.img")


def host_line():
    model = re.search(r"model name\s*: (.*)", read_text("/proc/cpuinfo"))
    thp = re.search(r"\[(\w+)\]", read_text("/sys/kernel/mm/transparent_hugepage/enabled"))
    return "%s, %d CPUs, Linux %s, python %s, transparent huge pages: %s, /dev/kvm %s" % (
        model.group(1) if model else "?", os.cpu_count(), os.uname().release, sys.version.split()[0], thp.group(1) if thp else "?",
        "usable" if os.access("/dev/kvm", os.R_OK | os.W_OK) else "not usable (TCG)")


def main(argv=None):
    ap = argparse.ArgumentParser(description="Host memory of idle Coal sandboxes, by process and mapping")
    ap.add_argument("--counts", default="1,5,10", help="how many sandboxes at once, comma list (default %(default)s)")
    ap.add_argument("--images", help="directory with kernel.bin, kernel.iso and disk.img")
    ap.add_argument("--server", default=os.path.join(ROOT, "tools", "coal-mcp", "server.py"), help="the gateway to start (default: this tree's)")
    ap.add_argument("--memory", type=int, default=512, help="guest RAM in MiB (default 512)")
    ap.add_argument("--accel", choices=("auto", "kvm", "tcg"), help="$COAL_ACCEL for the sandboxes")
    ap.add_argument("--env", action="append", default=[], metavar="K=V", help="extra environment for the gateways (repeatable)")
    ap.add_argument("--settle", type=float, default=5.0, help="seconds between the last start and the reading (default 5)")
    ap.add_argument("--parallel", type=int, default=os.cpu_count() or 1, help="how many to start at the same time (default: CPUs)")
    ap.add_argument("--timing", type=int, default=0, metavar="RUNS", help="also time start, command, fork and stop RUNS times")
    ap.add_argument("--as-forks", action="store_true", help="the sandboxes are coal_fork copies of one more VM instead of booted one by one")
    ap.add_argument("--no-fork", dest="fork", action="store_false", help="leave the fork out of --timing")
    ap.add_argument("--fork-many", type=int, default=0, metavar="N", help="with --timing: also N forks at once (agentbench uses 10)")
    ap.add_argument("--processes", action="store_true", help="also print one line per process")
    ap.add_argument("--label", default="", help="a name for this run in the JSON file")
    ap.add_argument("--json", help="write everything measured to this file")
    ap.add_argument("--scratch", default=tempfile.gettempdir())
    ap.add_argument("--pause-file", default=os.environ.get("AGENTBENCH_PAUSE_FILE"), help="wait while this file exists before starting anything")
    o = ap.parse_args(argv)
    o.images = find_images(o.images)
    if shutil.which("qemu-system-x86_64") is None:
        raise SystemExit("qemu-system-x86_64 is not installed")
    o.slot = o.slots = None
    try:                                            # on a host with the test kit: one admission slot for all of the sandboxes
        sys.path.insert(0, os.path.join(ROOT, "tools", "testkit"))
        from testkit import slots
        o.slots = slots
    except ImportError:
        pass
    print("host: " + host_line())
    print("images: %s; gateway: %s; guest RAM %d MiB%s" % (o.images, o.server, o.memory, "; " + " ".join(o.env) if o.env else ""))
    raw, results, times = [], [], {}
    try:
        for n in [int(x) for x in o.counts.split(",") if x]:
            r = measure(o, n, "%d-%d-%d" % (os.getpid(), n, int(time.time())))
            raw.append(r)
            results.append(summarise(r))
            print("%d sandbox%s: %.1f MiB each" % (n, "" if n == 1 else "es", results[-1]["per_sandbox"]), flush=True)
        if o.timing:
            times = timing(o, o.timing, "%d-t" % os.getpid())
    finally:
        if o.slot:
            o.slot.release()
    if raw:
        print("QEMU: " + raw[0]["qemu_command"])
    report(results, times, o)
    if o.processes:
        for r in raw:
            per_process(r)
    if o.json:
        with open(o.json, "w") as f:
            json.dump({"label": o.label, "host": host_line(), "env": o.env, "summary": results, "times": times, "raw": raw}, f, indent=1)


if __name__ == "__main__":
    main()
