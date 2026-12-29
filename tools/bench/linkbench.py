#!/usr/bin/env python3
"""Benchmark the path between an agent and the guest: MCP server -> gateway -> agentd link -> agentd.

    linkbench.py BUILD_DIR [--links default,com2,console,port] [--calls 50] [--large-mib 8] [--out NAME]
    linkbench.py BUILD_DIR --roundtrip [--links com2,port] [--sizes 0,1,4095,4096,4097,1048576,67108864]

BUILD_DIR is a CMake build directory that holds kernel.bin, kernel.iso and disk.img; it is used as it is
(COAL_PREBUILT=1), nothing is rebuilt. Coal is driven through tools/coal-mcp/server.py over MCP/stdio, exactly as an
agent drives it, so every number includes the MCP layer.

Per link it reports the latency of one tool call (coal_run of `true`, coal_read_file and coal_write_file of a 1 KiB
file on tmpfs and on the ext2 root) as median, p10 and p90 over --calls calls, and the throughput of one large file
written from a host file (host_path) and read back to one (save_to), checked by sha256. --roundtrip writes random
binary files of the given sizes, reads them back and compares the bytes; it exits 1 on any difference.

Links: "default" leaves COAL_VIRTIO unset (what a user gets), "com2" is COAL_VIRTIO=blk (agentd on the 16550 serial
port), "console" is COAL_VIRTIO=blk,console (agentd on the virtio console, a virtconsole) and "port" is
COAL_VIRTIO=blk,port (agentd on a virtio-serial port, a virtserialport; needs a gateway and kernel that know it).

Every result is labelled with the accelerator QEMU ran on: "tcg" numbers are emulated and say little about absolute
latency on hardware; "kvm" numbers are the ones to compare with other sandboxes. Results go to
results/link-<git-sha>-<accel>.json. Standard library only (Python 3.9+).
"""
import argparse
import hashlib
import json
import os
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / "harness"))
from mcpclient import McpClient  # noqa: E402

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
RESULTS = HERE / "results"
MIB = 1 << 20
LINKS = {"default": None, "com2": "blk", "console": "blk,console", "port": "blk,port"}
SMALL = 1024
ROUNDTRIP_SIZES = "0,1,4095,4096,4097,1048576,67108864"


def percentile(values, p):
    s = sorted(values)
    k = p * (len(s) - 1)
    i = int(k)
    return s[i] + (s[min(i + 1, len(s) - 1)] - s[i]) * (k - i)


def spread(values):
    return {"median": round(statistics.median(values), 3), "p10": round(percentile(values, 0.1), 3),
            "p90": round(percentile(values, 0.9), 3), "n": len(values)}


def sh(*cmd):
    return subprocess.run(cmd, cwd=REPO, capture_output=True, text=True).stdout.strip()


def accel():
    """The accelerator the gateway will pick (machine.accel_args): kvm when /dev/kvm is usable, unless COAL_ACCEL says tcg."""
    mode = os.environ.get("COAL_ACCEL", "auto") or "auto"
    return "kvm" if mode != "tcg" and os.access("/dev/kvm", os.R_OK | os.W_OK) else "tcg"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for block in iter(lambda: f.read(MIB), b""):
            h.update(block)
    return h.hexdigest()


def random_file(path, size):
    with open(path, "wb") as f:
        left = size
        while left:
            n = min(left, MIB)
            f.write(os.urandom(n))
            left -= n


class Guest:
    """One booted guest on one link, with a host scratch directory the gateway may read and write."""

    def __init__(self, build_dir, link, memory_mb):
        self.scratch = tempfile.mkdtemp(prefix="coal-linkbench-")
        env = {"COAL_PREBUILT": "1", "COAL_HOST_ROOTS": self.scratch,
               "COAL_MACHINE": os.environ.get("COAL_MACHINE") or "pc"}          # the machine the stored results were measured on
        if LINKS[link] is not None:
            env["COAL_VIRTIO"] = LINKS[link]
        saved = os.environ.pop("COAL_VIRTIO", None) if LINKS[link] is None else None    # "default" means unset
        try:
            self.mcp = McpClient(build_dir, memory_mb, env, "coal-linkbench")
        finally:
            if saved is not None:
                os.environ["COAL_VIRTIO"] = saved
        self.boot = self.mcp.tool("coal_boot", snapshot=True)       # disk writes are discarded: the image stays as built

    def tool(self, name, timeout=900, **args):
        return self.mcp.tool(name, timeout, **args)

    def timed(self, name, **args):
        t = time.perf_counter()
        self.mcp.tool(name, **args)
        return (time.perf_counter() - t) * 1000

    def close(self):
        self.mcp.close()
        for name in os.listdir(self.scratch):
            os.unlink(os.path.join(self.scratch, name))
        os.rmdir(self.scratch)


def latency(g, calls):
    content = "x" * (SMALL - 1) + "\n"
    out = {}
    for _ in range(5):                                              # warm the caches on both sides
        g.tool("coal_run", command="true")
        g.tool("coal_write_file", path="/tmp/lb-warm", content=content)
        g.tool("coal_read_file", path="/tmp/lb-warm")
    out["run_true_ms"] = spread([g.timed("coal_run", command="true") for _ in range(calls)])
    for where, d in (("tmpfs", "/tmp"), ("ext2", "/root")):
        g.tool("coal_run", command="mkdir -p %s/lb" % d)
        out["write_1k_%s_ms" % where] = spread(
            [g.timed("coal_write_file", path="%s/lb/f%d" % (d, i), content=content) for i in range(calls)])
        out["read_1k_%s_ms" % where] = spread(
            [g.timed("coal_read_file", path="%s/lb/f%d" % (d, i)) for i in range(calls)])
        out["rewrite_1k_%s_ms" % where] = spread(
            [g.timed("coal_write_file", path="%s/lb/f0" % d, content=content) for _ in range(calls)])
    return out


def transfer(g, size, guest_path="/tmp/lb-large"):
    """Writes a host file of `size` random bytes into the guest and reads it back; returns seconds and whether the bytes match."""
    src, back = os.path.join(g.scratch, "large.bin"), os.path.join(g.scratch, "large.back")
    random_file(src, size)
    t = time.perf_counter()
    g.tool("coal_write_file", timeout=3600, path=guest_path, host_path=src)
    w = time.perf_counter() - t
    t = time.perf_counter()
    g.tool("coal_read_file", timeout=3600, path=guest_path, save_to=back)
    r = time.perf_counter() - t
    same = os.path.getsize(back) == size and sha256_file(src) == sha256_file(back)
    g.tool("coal_remove", path=guest_path)
    os.unlink(src)
    os.unlink(back)
    return w, r, same


def bench(args, links):
    result = {"git": sh("git", "rev-parse", "--short", "HEAD"), "dirty": bool(sh("git", "status", "--porcelain", "--", "tools", "src")),
              "accel": accel(), "qemu": sh("qemu-system-x86_64", "--version").splitlines()[0] if sh("qemu-system-x86_64", "--version") else "",
              "host_cpus": os.cpu_count(), "calls": args.calls, "links": {}}
    note = "EMULATED (QEMU TCG): not comparable with hardware" if result["accel"] == "tcg" else "KVM"
    print("linkbench %s%s, %s, %d calls per figure" % (result["git"], "+" if result["dirty"] else "", note, args.calls))
    for link in links:
        g = Guest(args.build_dir, link, args.memory)
        try:
            r = latency(g, args.calls)
            used = link_in_use(g)
            serial = used.startswith("COM2") or (used == "?" and link in ("default", "com2"))   # "?": a gateway from before the link line
            size = int((args.large_mib_com2 if serial else args.large_mib) * MIB)
            w, rd, same = transfer(g, size)
            r["large_bytes"] = size
            r["large_write_mib_s"] = round(size / MIB / w, 3)
            r["large_read_mib_s"] = round(size / MIB / rd, 3)
            r["large_intact"] = same
            r["link"] = used
        finally:
            g.close()
        result["links"][link] = r
        print("\n%s (agentd link: %s)" % (link, r["link"]))
        for k, v in r.items():
            if isinstance(v, dict):
                print("  %-22s median %8.2f   p10 %8.2f   p90 %8.2f" % (k, v["median"], v["p10"], v["p90"]))
        print("  large file %.0f MiB: write %.2f MiB/s, read %.2f MiB/s, %s"
              % (size / MIB, r["large_write_mib_s"], r["large_read_mib_s"], "bytes intact" if same else "BYTES DIFFER"))
        if not same:
            raise SystemExit("linkbench: the large file came back different on %s" % link)
    RESULTS.mkdir(exist_ok=True)
    out = RESULTS / ("%s.json" % (args.out or "link-%s-%s" % (result["git"], result["accel"])))
    out.write_text(json.dumps(result, indent=1) + "\n")
    print("\nwrote %s" % out)


def link_in_use(g):
    """The agentd link as coal_status names it ("link: ..."), or "?" for a gateway that does not say."""
    for line in g.tool("coal_status").splitlines():
        if line.startswith("link:"):
            return line.split(":", 1)[1].strip()
    return "?"


def roundtrip(args, links):
    sizes = [int(x) for x in args.sizes.split(",")]
    bad = 0
    print("round trips, %s" % ("EMULATED (QEMU TCG)" if accel() == "tcg" else "KVM"))
    for link in links:
        g = Guest(args.build_dir, link, args.memory)
        try:
            for size in sizes:
                where = "/tmp/lb-rt" if size <= 16 * MIB else "/root/lb-rt"      # tmpfs lives in guest RAM
                w, r, same = transfer(g, size, where)
                bad += not same
                print("  %-8s %10d bytes  write %7.2fs  read %7.2fs  %s" % (link, size, w, r, "identical" if same else "DIFFERENT"))
        finally:
            g.close()
    if bad:
        raise SystemExit("linkbench: %d round trip(s) returned different bytes" % bad)
    print("all round trips identical")


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("build_dir")
    ap.add_argument("--links", default="default,com2,console,port", help="comma list of %s" % ", ".join(LINKS))
    ap.add_argument("--calls", type=int, default=50, help="calls per latency figure (default 50)")
    ap.add_argument("--large-mib", type=float, default=8, help="size of the large file (default 8)")
    ap.add_argument("--large-mib-com2", type=float, default=1, help="size of the large file on the com2 link, which is slow (default 1)")
    ap.add_argument("--memory", type=int, default=512, help="guest RAM in MiB (default 512)")
    ap.add_argument("--out", help="result file name without .json")
    ap.add_argument("--roundtrip", action="store_true", help="byte-exact round trips instead of timings")
    ap.add_argument("--sizes", default=ROUNDTRIP_SIZES, help="--roundtrip sizes in bytes (default %s)" % ROUNDTRIP_SIZES)
    args = ap.parse_args()
    links = [x for x in args.links.split(",") if x]
    for x in links:
        if x not in LINKS:
            ap.error("unknown link %r" % x)
    for name in ("kernel.bin", "kernel.iso", "disk.img"):
        if not os.path.exists(os.path.join(args.build_dir, name)):
            ap.error("%s is missing from %s: build first (cmake -S src/CoalOS -B DIR && cmake --build DIR)" % (name, args.build_dir))
    (roundtrip if args.roundtrip else bench)(args, links)


if __name__ == "__main__":
    main()
