#!/usr/bin/env python3
"""Recorded agent sessions (coal_session_*): five steps over the agent link in one recording, replayed with no host.

    session_test.py --build-dir BUILD [--replays N]

Steps include one that reads the guest clock, one that writes a file a later step reads, and one that fails. Every replay
must print the same console (sha256, which includes agentd's @@AGENTD audit lines) and the same per-step hashes and guest
instruction counts. Needs a host admission slot (coaltest takes one; the recorder holds it per QEMU run).
"""
import argparse
import glob
import hashlib
import os
import shutil
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

FAILED = os.path.join(tempfile.gettempdir(), "session-test-failed")
failures = []


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, detail), flush=True)


STEPS = [
    ("echo hello; uname -s", 0),
    ("cat /proc/uptime; date +%s", 0),
    ("echo remembered > /tmp/note; seq 1 50 | tail -n 3 > /tmp/tail", 0),
    ("cat /tmp/note /tmp/tail; ls /tmp | wc -l", 0),
    ("echo about to fail >&2; cat /no/such/file", 1),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("--replays", type=int, default=10)
    ap.add_argument("--jobs", action="store_true", help="also spawn, signal and wait for background jobs (known to stall or diverge: replay.md)")
    a = ap.parse_args()
    from coal_gateway import recorder
    for old in glob.glob(os.path.join(tempfile.gettempdir(), "session-test-*")):      # leftovers of a crashed run
        if old != FAILED and time.time() - os.path.getmtime(old) > 3600:
            shutil.rmtree(old, ignore_errors=True)
    dest = tempfile.mkdtemp(prefix="session-test-")
    s = None
    try:
        s = recorder.Session(a.build_dir, dest=dest)
        s.start()
        got = []
        for cmd, _ in STEPS:
            got.append(s.run(cmd))
        check("steps ran in order", [g["step"] for g in got] == [1, 2, 3, 4, 5])
        check("a later step reads the file an earlier step wrote",
              "remembered" in got[3]["stdout"] and "50" in got[3]["stdout"], got[3]["stdout"])
        check("the failing step is a result, with its exit code and stderr", got[4]["exit_code"] != 0 and "about to fail" in got[4]["stderr"],
              str(got[4]))
        check("the clock step returned the guest's uptime", got[1]["stdout"].split()[0].replace(".", "").isdigit(), got[1]["stdout"])
        data = b"uploaded line\n" * (3 * s.client.hello.get("fs_chunk", 4096) // 14)     # about four chunks (base64 grows by a third)
        w = s.write_file("/tmp/up.txt", data)
        r = s.run("wc -c /tmp/up.txt")
        check("an uploaded file is in the guest (hash-audited upload)", w["bytes"] == len(data) and r["stdout"].split()[0] == str(len(data)), r["stdout"])
        try:
            s.write_file("/no/such/dir/f", b"x")
            check("an upload to a missing directory fails", False)
        except Exception as e:                               # noqa: BLE001
            check("an upload to a missing directory fails, and is a step", "No such file" in str(e) and "error" in s.manifest["steps"][-1], str(e))
        if a.jobs:
            j1 = s.spawn("echo background; exit 7")
            s.wait_job(j1["job_id"])
            j2 = s.spawn("sleep 100")
            s.signal(j2["job_id"], 15)
            s.wait_job(j2["job_id"])
        m = s.end()                                         # replays once and compares inside
        check("recorded and replayed once at the end", "error" not in m)
        check("manifest records the rr tick and the guest options", m["rr_tick_ms"] == 1 and "coal.rr=1" in m["session_args"])
        ex = [st for st in m["steps"] if st["op"] == "exec"]
        check("audited steps (exec, upload%s); every exec has an instruction count, increasing" % (", spawn, signal" if a.jobs else ""),
              len(m["steps"]) == (11 if a.jobs else 8) and all("end_insn" in st for st in ex) and [st["end_insn"] for st in ex] == sorted(st["end_insn"] for st in ex))
        kinds = [(e["kind"], e.get("exit")) for e in m["audit"]]
        check("the guest audited the upload chunks", [k for k, _ in kinds].count("fs.write.done") >= 2, str(kinds))
        if a.jobs:
            check("the guest audited the job exits and the signal", ("job.exit", "7") in kinds and "job.signal.done" in [k for k, _ in kinds], str(kinds))
        check("guest hashes equal the host's for the command of step 1",
              m["steps"][0]["cmd_sha256"] == hashlib.sha256(STEPS[0][0].encode()).hexdigest())
        first = None
        for n in range(1, a.replays + 1):
            r = recorder.replay(a.build_dir, m["dir"])
            check("replay %d identical (console incl. audit lines, step hashes, instruction counts)" % n, r["identical"],
                  "; ".join(r["differences"]))
            key = [(st["i"], st["end_insn"], st["stdout"]) for st in r["steps"]]
            first = first or key
            check("replay %d reports the recorded steps" % n, key == first)
        # an edited step is reported by name, and the output that the agent saw is compared as text
        m2 = recorder.load(m["dir"])
        m2["steps"][1].update(command="python3 -m pytest -q", stdout="412 passed in 9.1s\n")
        recorder._write(m["dir"], m2)
        r = recorder.replay(a.build_dir, m["dir"])
        check("an edited command and output are reported by name", not r["identical"] and {"step 2: command", "step 2: stdout"} <=
              {x.split(": the manifest")[0] for x in r["differences"]}, str(r["differences"]))
        recorder._write(m["dir"], m)
        # refused: another kernel, and another set of guest options (the rr tick)
        for what, key, val in (("another kernel", "kernel_sha256", "0" * 64), ("another rr tick setting", "session_args", "root=ram")):
            m2 = recorder.load(m["dir"])
            m2[key] = val
            recorder._write(m["dir"], m2)
            try:
                recorder.replay(a.build_dir, m["dir"])
                check("a bundle of %s is refused" % what, False)
            except Exception as e:              # noqa: BLE001
                check("a bundle of %s is refused" % what, "same build" in str(e), str(e))
            m2[key] = m[key]
            recorder._write(m["dir"], m2)
    except BaseException:
        try:
            s._abort()                                       # never leave a QEMU behind
        except Exception:                                    # noqa: BLE001
            pass
        for big in glob.glob(os.path.join(dest, "*", "rr.bin")):                            # a stuck recording is huge
            if os.path.getsize(big) > 64 << 20:
                os.remove(big)
        shutil.rmtree(FAILED, ignore_errors=True)                                          # only the newest failure stays
        os.rename(dest, FAILED)
        print("session_test: bundles kept in %s (rr.bin over 64 MiB removed)" % FAILED, flush=True)
        raise
    else:
        shutil.rmtree(dest, ignore_errors=True)
    print("session_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
