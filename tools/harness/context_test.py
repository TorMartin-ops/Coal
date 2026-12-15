#!/usr/bin/env python3
"""Context sync: a host directory mounted in a recorded guest as /ctx/proj, fetched file by file as the guest opens files.

    context_test.py --build-dir BUILD [--replays N]

A small "project" is built in the guest with shell tools (the session guest has no compiler): the build reads three of the
files, and the test asserts that exactly those were fetched (stat, ls and find fetch nothing), that secrets are not in the
tree, that a multi-chunk file arrives byte for byte, that a chunk nobody asked for is refused, that the host tree is
untouched by guest writes, and that the session replays identically with no host. Needs a host admission slot.
"""
import argparse
import glob
import os
import shutil
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

FAILED = os.path.join(tempfile.gettempdir(), "context-test-failed")
failures = []


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, detail), flush=True)


def put(root, rel, data):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data if isinstance(data, bytes) else data.encode())


def make_project(root):
    put(root, "build.sh", "#!/bin/sh\ncat src/main.txt src/util.txt include/config.h > /tmp/out.txt\nwc -c < /tmp/out.txt\n")
    put(root, "src/main.txt", "main: uses UTIL and CONFIG\n")
    put(root, "src/util.txt", "util: helper lines\n" * 5)
    put(root, "include/config.h", "#define CONFIG 1\n")
    put(root, "src/unused.txt", "never read by the build\n")
    put(root, "docs/manual.txt", "word " * 40000)                       # 200 KB, never read
    put(root, "tests/test_a.txt", "t\n")
    big = bytes((i * 7 + 3) % 251 for i in range(150000))              # three chunks
    put(root, "data/big.bin", big)
    put(root, ".env", "TOKEN=hunter2\n")
    put(root, ".ssh/id_rsa", "-----BEGIN KEY-----\n")
    put(root, "deploy/server.pem", "pem\n")
    os.symlink("main.txt", os.path.join(root, "src", "link.txt"))
    os.symlink("../../outside", os.path.join(root, "src", "escape"))
    return big


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--replays", type=int, default=3)
    a = ap.parse_args()
    from coal_gateway import context, recorder
    from coal_gateway.errors import ToolError
    for old in glob.glob(os.path.join(tempfile.gettempdir(), "context-test-*")):
        if old != FAILED and time.time() - os.path.getmtime(old) > 3600:
            shutil.rmtree(old, ignore_errors=True)
    dest = tempfile.mkdtemp(prefix="context-test-")
    proj = os.path.join(dest, "host", "proj")
    os.makedirs(proj)
    s = None
    try:
        big = make_project(proj)
        host_before = context.scan(proj, roots=[proj])["root_id"]
        os.environ["COAL_CONTEXT_ROOTS"] = os.path.join(dest, "host")
        os.environ["COAL_CONTEXT_CAS"] = os.path.join(dest, "cas")
        s = recorder.Session(a.build_dir, dest=os.path.join(dest, "bundles"))
        s.start()
        info = s.mount_context(proj, "proj")
        check("the guest accepted the manifest (its root hash equals the host's)", info["root_id"] == host_before and info["files"] >= 8, str(info))
        check("secrets are withheld (3 paths) and the escaping symlink is skipped", info["denied"] >= 3 and info["skipped"].get("symlink leaving the root") == 1, str(info))
        r = s.run("find /ctx/proj -type f | wc -l; ls -A /ctx/proj; stat /ctx/proj/docs/manual.txt; ls -l /ctx/proj/src")
        check("listing and stat work on stubs", r["exit_code"] == 0 and "manual.txt" in r["stdout"] and "200000" in r["stdout"], r["stdout"])
        st = s.context_status("proj")
        check("nothing was fetched by ls, find and stat", st["fetched"] == [] and st["fetched_bytes"] == 0, str(st))
        r = s.run("cd /ctx/proj && sh build.sh")
        want = len("main: uses UTIL and CONFIG\n") + len("util: helper lines\n") * 5 + len("#define CONFIG 1\n")
        check("the build ran on mounted files", r["exit_code"] == 0 and r["stdout"].split()[-1] == str(want), r["stdout"] + r["stderr"])
        st = s.context_status("proj")
        check("exactly the files the build touched were fetched",
              sorted(st["fetched"]) == ["build.sh", "include/config.h", "src/main.txt", "src/util.txt"], str(st["fetched"]))
        s.write_file("/tmp/expect.bin", big)
        r = s.run("cmp /ctx/proj/data/big.bin /tmp/expect.bin && echo same; wc -c < /ctx/proj/data/big.bin")
        check("a three-chunk file arrives byte for byte", r["exit_code"] == 0 and "same" in r["stdout"], r["stdout"] + r["stderr"])
        r = s.run("cat /ctx/proj/.env; ls /ctx/proj/.ssh /ctx/proj/deploy 2>&1; ls /ctx/proj/src/escape")
        check("a withheld secret is not in the guest", r["exit_code"] != 0 and "hunter2" not in r["stdout"] + r["stderr"], r["stdout"] + r["stderr"])
        r = s.run("echo added >> /ctx/proj/src/main.txt && cat /ctx/proj/src/main.txt && cat /ctx/proj/src/link.txt")
        check("guest writes stay in the guest, a symlink inside the tree works", r["exit_code"] == 0 and r["stdout"].count("added") == 2, r["stdout"] + r["stderr"])
        with open(os.path.join(proj, "src", "main.txt")) as f:
            check("the host file is unchanged", f.read() == "main: uses UTIL and CONFIG\n")
        import base64
        try:
            s.client.request("ctx.data", data=base64.b64encode(b"nobody asked for this chunk").decode())
            check("a chunk nobody asked for is refused", False)
        except ToolError as e:
            check("a chunk nobody asked for is refused", "waiting" in str(e), str(e))
        # A manifest whose file entry runs through a symbolic link it created: agentd walks directories by descriptor
        # without following links, so the entry is refused and nothing appears where the link points.
        evil = ("l\t777\t0\t0\tlnk\t/tmp\t\n" "f\t644\t3\t0\tlnk/ctx-planted\t\t" + "ab" * 32 + "\n").encode()
        s.client.request("ctx.begin", cmd="evil")
        try:
            s.client.request("ctx.add", cmd="evil", data=base64.b64encode(evil).decode())
            refused = False
        except Exception as e:                                  # noqa: BLE001 - agentd answers with an error
            refused = "parent" in str(e) or "create" in str(e)
        r = s.run("test -e /tmp/ctx-planted && echo PLANTED; echo done")
        check("a manifest entry through a symbolic link is refused", refused and "PLANTED" not in r["stdout"], "%s %r" % (refused, r))
        put(proj, "tests/test_a.txt", "T\n")                      # the host file changes after the mount (same size)
        t0 = time.time()
        r = s.run("cat /ctx/proj/tests/test_a.txt")
        check("a chunk that changed on the host is refused at once, not served and not waited for",
              r["exit_code"] != 0 and time.time() - t0 < 20 and "t" not in r["stdout"].replace("\n", "") and ("stale" in r["stderr"].lower() or "i/o" in r["stderr"].lower() or r["stderr"]),
              "%r %.1fs" % (r, time.time() - t0))
        put(proj, "tests/test_a.txt", "t\n")
        r = s.run("echo trunc > /ctx/proj/src/unused.txt; cat /ctx/proj/src/unused.txt")
        check("truncating a stub does not fetch it", r["stdout"].strip() == "trunc", r["stdout"])
        # --- write-back: edit two files and add one in the guest, review the diff, apply, refuse a concurrent host edit ---
        r = s.run("echo '#define CONFIG 2' > /ctx/proj/include/config.h; echo 'a new file' > /ctx/proj/src/new.txt; mkdir -p /ctx/proj/gen; echo g > /ctx/proj/gen/x.txt; "
                  "echo leaked > /ctx/proj/.env; echo k > /ctx/proj/id_rsa")
        check("edits in the guest", r["exit_code"] == 0, r["stderr"])
        before = {rel: open(os.path.join(proj, rel), "rb").read() for rel in ("src/main.txt", "include/config.h", "src/unused.txt", "docs/manual.txt")}
        d = s.ctx.diff("proj")
        paths = {c["path"]: c["status"] for c in d["changes"]}
        check("the diff lists exactly what the guest changed", paths == {"src/main.txt": "modified", "include/config.h": "modified", "src/unused.txt": "modified",
                                                                        "src/new.txt": "added", "gen/x.txt": "added", ".env": "added", "id_rsa": "added"}, str(paths))
        check("the diff is a unified diff", "+#define CONFIG 2" in d["diff"] and "-#define CONFIG 1" in d["diff"], d["diff"][:300])
        try:
            s.ctx.apply("proj", d["diff_sha256"])
            check("a diff with withheld secrets is refused whole", False)
        except ToolError as e:
            check("a diff with withheld secrets is refused whole", "withheld" in str(e), str(e))
        check("nothing was written", all(open(os.path.join(proj, rel), "rb").read() == v for rel, v in before.items()) and not os.path.exists(os.path.join(proj, "src/new.txt")))
        try:
            s.ctx.apply("proj", d["diff_sha256"], paths=["src/main.txt", "include/config.h", "src/unused.txt", "src/new.txt", "gen/x.txt"])
            applied_ok = True
        except ToolError as e:
            applied_ok = False
            check("apply the reviewed paths", False, str(e))
        if applied_ok:
            r = s.run("cat /ctx/proj/src/main.txt /ctx/proj/include/config.h /ctx/proj/src/unused.txt /ctx/proj/src/new.txt /ctx/proj/gen/x.txt")
            host = "".join(open(os.path.join(proj, rel)).read() for rel in ("src/main.txt", "include/config.h", "src/unused.txt", "src/new.txt", "gen/x.txt"))
            check("the host tree matches the guest after the apply", host == r["stdout"], "%r vs %r" % (host, r["stdout"]))
            check("withheld files stayed out of the host", not os.path.exists(os.path.join(proj, ".env.new")) and open(os.path.join(proj, ".env")).read() == "TOKEN=hunter2\n"
                  and not os.path.exists(os.path.join(proj, "id_rsa")))
        r = s.run("echo 'second edit' > /ctx/proj/src/new.txt; echo 'edit' >> /ctx/proj/include/config.h")
        d2 = s.ctx.diff("proj")
        check("the second diff is against what was applied", {c["path"] for c in d2["changes"] if c["path"] not in (".env", "id_rsa")} == {"src/new.txt", "include/config.h"},
              str([c["path"] for c in d2["changes"]]))
        put(proj, "include/config.h", "#define CONFIG 99 /* edited on the host meanwhile */\n")
        try:
            s.ctx.apply("proj", d2["diff_sha256"], paths=["src/new.txt", "include/config.h"])
            check("a concurrent host edit is refused", False)
        except ToolError as e:
            check("a concurrent host edit is refused", "changed on host" in str(e), str(e))
        check("the refusal wrote nothing", open(os.path.join(proj, "src/new.txt")).read() == "a new file\n"
              and open(os.path.join(proj, "include/config.h")).read().startswith("#define CONFIG 99"))
        m = s.end()                                             # replays once inside
        check("recorded and replayed once at the end", "error" not in m, m.get("error", ""))
        c = m["context"][0]
        check("the bundle names the mount, its root hash and what was fetched",
              c["root_id"] == host_before and "src/util.txt" in c["fetched"] and "docs/manual.txt" not in c["fetched"], str(c.get("fetched")))
        wb = m.get("context_writeback", [])
        check("the apply is recorded in the bundle (who, diff hash, paths)", len(wb) == 1 and wb[0]["diff_sha256"] == d["diff_sha256"] and len(wb[0]["applied"]) == 5 and wb[0]["who"],
              str(wb))
        check("the bundle holds the manifest", os.path.exists(os.path.join(m["dir"], "context-proj.json")))
        mounted = [e for e in m["audit"] if e["kind"] == "ctx.mounted"]
        check("the guest's audit stream carries the root hash", len(mounted) == 1 and mounted[0]["root"] == host_before)
        refused = [e for e in m["audit"] if e["kind"] == "ctx.refused"]
        check("the refusal is an audit line with its reason", len(refused) == 1 and refused[0].get("reason") == "changed", str(refused))
        fetches = [e for e in m["audit"] if e["kind"] == "ctx.fetch"]
        check("every fetched file is an audited line", len(fetches) >= 5, str(len(fetches)))
        shutil.rmtree(os.path.join(dest, "host"))                # the host is gone: a replay needs nothing from it
        first = None
        for n in range(1, a.replays + 1):
            v = recorder.replay(a.build_dir, m["dir"])
            check("replay %d identical with no host and no CAS" % n, v["identical"], "; ".join(v["differences"]))
            key = [(st_["i"], st_["end_insn"], st_["stdout"]) for st_ in v["steps"]]
            first = first or key
            check("replay %d reports the recorded steps" % n, key == first)
    except BaseException:
        try:
            if s:
                s._abort()
        except Exception:                                    # noqa: BLE001
            pass
        for big_ in glob.glob(os.path.join(dest, "bundles", "*", "rr.bin")):
            if os.path.getsize(big_) > 64 << 20:
                os.remove(big_)
        shutil.rmtree(FAILED, ignore_errors=True)
        os.rename(dest, FAILED)
        print("context_test: bundles kept in %s" % FAILED, flush=True)
        raise
    else:
        if failures:                                             # the bundle of a run with a failed check is the evidence
            for big_ in glob.glob(os.path.join(dest, "bundles", "*", "rr.bin")):
                if os.path.getsize(big_) > 64 << 20:
                    os.remove(big_)
            shutil.rmtree(FAILED, ignore_errors=True)
            os.rename(dest, FAILED)
            print("context_test: bundles kept in %s" % FAILED, flush=True)
        else:
            shutil.rmtree(dest, ignore_errors=True)
    print("context_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
