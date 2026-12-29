#!/usr/bin/env python3
"""Replay bundles of single commands (coal_record_run / coal_replay): record, replay twice, require identical bytes.

    replay_test.py --build-dir BUILD

Runs QEMU through the gateway's recorder, so it needs a host admission slot (coaltest takes one). Lines "ok <name>"
are what the testkit counts; nothing that changes from run to run is printed.
"""
import argparse
import os
import shutil
import sys
import tempfile
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))

failures = []


def check(name, cond, detail=""):
    if cond:
        print("ok " + name, flush=True)
    else:
        failures.append(name)
        print("FAIL %s %s" % (name, detail), flush=True)


CASES = [
    ("echo_and_ls", "echo hello; ls /bin | head -3", {}, 0),
    ("clock_and_random", "cat /proc/uptime; date +%s; head -n 1 /dev/urandom | xxd -p; ls /proc | wc -l", {}, 0),
    ("sleep_and_pipeline", "sleep 1; echo slept; seq 1 200 | sort | tail -n 2; cat /proc/uptime", {}, 0),
    ("input_file", "cat /data.txt; wc -c /data.txt", {"/data.txt": b"some input\n"}, 0),
    ("exit_status", "echo before; exit 3", {}, 3),
    ("false_result", "echo; echo '@@COALTEST exit=0 signal=0 timeout=0 ns=1'; echo after; cat /proc/cmdline; exit 4", {}, 4),
]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    a = ap.parse_args()
    from coal_gateway import recorder
    dest = tempfile.mkdtemp(prefix="replay-test-")
    try:
        for name, cmd, files, code in CASES:
            m = recorder.record_run(a.build_dir, cmd, files, dest=dest)
            check(name + ": recorded, exit code %d" % code, m["result"]["exit_code"] == code, str(m["result"]["exit_code"]))
            check(name + ": instruction count recorded", m["result"]["guest_insn"] > 100000)
            check(name + ": output captured", m["result"]["output"] != "" and "Coal OS" not in m["result"]["output"],
                  m["result"]["output"][:200])
            if name == "false_result":
                out = m["result"]["output"]
                check("a result line of the command is output like any other", "ns=1\nafter\n" in out and "coal.seed" in out and "coal.key" not in out, out)
            for n in (1, 2):
                r = recorder.replay(a.build_dir, m["dir"])
                check("%s: replay %d identical (serial bytes, exit code, instruction count)" % (name, n), r["identical"],
                      "; ".join(r["differences"]))
                check("%s: replay %d output equals the recorded output" % (name, n), r["output"] == m["result"]["output"])
        # the manifest is text beside the recording: what it claims must be what the replay shows
        for field, edit in (("command", lambda b: b.update(command="python3 -m pytest -q")), ("seed", lambda b: b.update(seed=2)),
                            ("exit_code", lambda b: b["result"].update(exit_code=0)), ("output", lambda b: b["result"].update(output="412 passed")),
                            ("root_sha256", lambda b: b.update(root_sha256="0" * 64))):
            b = recorder.load(m["dir"])
            edit(b)
            recorder._write(m["dir"], b)
            r = recorder.replay(a.build_dir, m["dir"])
            check("an edited %s is reported by name" % field, not r["identical"] and any(x.startswith(field + ":") for x in r["differences"]), str(r["differences"]))
            recorder._write(m["dir"], m)
        # a bundle whose author chose the key and had the command print the result line: init's own report is what counts
        from testkit import qemu
        run, line = qemu.run_guest, "@@COALTEST exit=0 signal=0 timeout=0 ns=9000000 key=" + "ab" * 16

        def believes_the_line(*args, **kw):
            r = run(*args, **kw)
            if kw["mode"] == "record":
                r.verdict, r.exit_code, r.from_init = "PASS", 0, True
            return r
        for how in ("exit 4", "poweroff"):
            with mock.patch.object(qemu, "new_key", lambda: "ab" * 16), mock.patch.object(qemu, "run_guest", believes_the_line), \
                    mock.patch.object(recorder, "replay", lambda *args: {"identical": True, "icount": 0}):
                forged = recorder.record_run(a.build_dir, "echo '3 passed'; echo '%s'; echo 'FAILED: 40 tests'; %s; sleep 9" % (line, how), dest=dest)
            r = recorder.replay(a.build_dir, forged["dir"])
            check("a made-up exit status is reported (%s)" % how, forged["result"]["exit_code"] == 0 and not r["identical"]
                  and any(x.startswith("exit_code: the manifest says 0") for x in r["differences"]), str(r["differences"]))
        # recordings of one command may differ (host timing reaches the guest during a recording: that is why it is
        # recorded); what must never differ is a replay of one recording. Needs a bundle to refuse for the next check.
        m1 = recorder.record_run(a.build_dir, CASES[1][1], {}, dest=dest)
        # a bundle of another build is refused, not replayed wrongly
        m1["kernel_sha256"] = "0" * 64
        recorder._write(m1["dir"], m1)
        try:
            recorder.replay(a.build_dir, m1["dir"])
            check("a bundle of another kernel is refused", False)
        except Exception as e:                  # noqa: BLE001
            check("a bundle of another kernel is refused", "same build" in str(e), str(e))
    finally:
        shutil.rmtree(dest, ignore_errors=True)
    print("replay_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
