"""Repro bundles: a failing guest test is re-run under QEMU record/replay and everything needed to replay it is kept.

A bundle directory holds the kernel and disk image the test ran on (with their hashes), the command line and seed,
the record/replay log (rr.bin), the serial logs of the failing run, the recorded run and the replay, the gateway run log
for host-driven tests, and replay.sh, which replays the recording with or without gdb attached. The replay is verified
here: its serial output must equal the recording byte for byte.
"""
import glob
import json
import os
import shlex
import shutil
import subprocess
import time

from . import qemu
from .model import PASS

GDB_PORT = 1234


def _copy(src, dst):
    subprocess.run(["cp", "--sparse=always", src, dst], check=True)


def replay_script(argv, shift):
    """replay.sh: paths are relative to the bundle, so the bundle can be moved to another machine."""
    q = " ".join(shlex.quote(a) for a in argv)
    return f"""#!/bin/sh
# Replays the recorded run. `sh replay.sh` runs it to the end and checks the serial output;
# `sh replay.sh gdb` stops at the first instruction and attaches gdb (reverse-step and reverse-continue work).
# QEMU runs under the host admission slot and under a wall-clock limit (COAL_REPLAY_TIMEOUT seconds, default 900), so a
# replay that hangs cannot hold the slot: record/replay can hang with sleep=off.
cd "$(dirname "$0")" || exit 1
rm -rf replay && mkdir replay
export TMPDIR="$PWD/replay"
LIMIT="${{COAL_REPLAY_TIMEOUT:-900}}"
SLOTS="${{COAL_TESTKIT_SLOT_DIR:-/tmp/coal-testkit-$(id -u)}}"
SLOT="$SLOTS/0"
mkdir -p -m 700 "$SLOTS"
if [ -z "$COAL_TESTKIT_SLOT_DIR" ] && [ -z "$(find "$SLOTS" -maxdepth 0 -type d -user "$(id -u)" -perm 700)" ] || [ -L "$SLOT" ]; then
    echo "$SLOTS is not a private directory of this user, or its slot file is a link: set COAL_TESTKIT_SLOT_DIR to another directory" >&2; exit 1
fi
if [ -n "$COAL_TESTKIT_SLOT_HELD" ]; then ADMIT=""; else ADMIT="flock $SLOT"; fi     # a tool that already holds a slot must not queue for another
if [ "$1" = gdb ]; then
    PORT=$((20000 + $$ % 20000))
    $ADMIT timeout -s KILL "$LIMIT" qemu-system-x86_64 {q} -gdb tcp::$PORT -S &
    qemu_pid=$!
    trap 'kill $qemu_pid 2>/dev/null' EXIT
    timeout "$LIMIT" gdb kernel.bin -ex "target remote :$PORT" -ex 'break kernel_main_init' -ex 'continue'
else
    $ADMIT timeout -s KILL "$LIMIT" qemu-system-x86_64 {q}
    rc=$?
    [ $rc -eq 137 ] && {{ echo "replay stopped after ${{LIMIT}} s (hung or too slow); see COAL_REPLAY_TIMEOUT" >&2; exit 124; }}
    cmp replay/serial.log record/serial.log && echo "replay identical to the recording"
fi
"""


def make_bundle(test, ctx, result, bundle_root, started_at=0, record=True):
    """Returns the bundle directory (str). `result` is the failing Result; guest tests get the record/replay run."""
    first = result.runs[-1]
    seed = first.seed
    name = "%s-%s-seed%d" % (test.suite, test.name, seed)
    d = os.path.join(bundle_root, name)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    manifest = {"test": test.id, "seed": seed, "verdict": result.verdict, "detail": result.detail,
                "qemu": qemu.qemu_version()}
    for i, r in enumerate(result.runs):
        with open(os.path.join(d, "output_run%d_seed%d.log" % (i + 1, r.seed)), "w") as f:
            f.write(r.output)
    if test.guest and not record:
        manifest["record_replay"] = "skipped (--no-record or --no-repro); the serial log of each run is output_run*.log"
    elif test.guest:
        _guest_part(test, ctx, seed, d, manifest)
    else:
        logs = [p for p in glob.glob(os.path.join(ctx.build.dir, "runs", "*.jsonl"))
                if os.path.getmtime(p) >= started_at]
        for p in logs:
            os.makedirs(os.path.join(d, "gateway_runlog"), exist_ok=True)
            shutil.copy(p, os.path.join(d, "gateway_runlog"))
        manifest["gateway_runlog"] = [os.path.basename(p) for p in logs]
        manifest["record_replay"] = "not available: the test drives QEMU from the host; see its logs"
    with open(os.path.join(d, "manifest.json"), "w") as f:
        json.dump(manifest, f, indent=2, sort_keys=True)
    return d


def _guest_part(test, ctx, seed, d, manifest):
    spec = test.guest
    spec = type(spec)(**{**spec.__dict__, "accel": "tcg", "key": qemu.new_key()})      # one key: the replay must print the recording's bytes
    shutil.copy(ctx.build.kernel, os.path.join(d, "kernel.bin"))
    _copy(ctx.build.disk_for(spec.fs), os.path.join(d, "disk.img"))
    manifest.update(kernel_sha256=ctx.build.kernel_sha, disk_sha256=ctx.build.disk_sha, shift=ctx.shift,
                    cmdline=" ".join(qemu.kernel_cmdline(spec, seed)))
    rec = os.path.join(d, "record")
    res = qemu.run_guest(spec, os.path.join(d, "kernel.bin"), os.path.join(d, "disk.img"), seed, mode="record",
                         rrfile=os.path.join(d, "rr.bin"), shift=ctx.shift, workdir=rec, wall_s=900)
    manifest["record_verdict"] = res.verdict
    if res.verdict in ("WATCHDOG", "CRASH"):
        manifest["record_failed"] = "record failed: %s" % res.detail
    manifest["reproduced_under_record"] = res.verdict != PASS
    manifest["rr_bytes"] = os.path.getsize(os.path.join(d, "rr.bin")) if os.path.exists(os.path.join(d, "rr.bin")) else 0
    disk_rel = "disk.img"
    if spec.files:                                      # the recording used a private copy with files added
        disk_rel = os.path.join("record", "root.img")
    args = qemu.build_args(spec, "kernel.bin", disk_rel, "replay", seed, "replay", "rr.bin", ctx.shift)
    with open(os.path.join(d, "replay.sh"), "w") as f:
        f.write(replay_script(args, ctx.shift))
    os.chmod(os.path.join(d, "replay.sh"), 0o755)
    manifest["replay_command"] = "sh %s" % os.path.join(d, "replay.sh")
    manifest["replay_gdb_command"] = "sh %s gdb" % os.path.join(d, "replay.sh")
    # verify the replay: same serial bytes as the recording (not when the recording itself did not complete)
    if "record_failed" in manifest:
        manifest["replay_identical"] = False
        return
    os.makedirs(os.path.join(d, "replay"), exist_ok=True)
    try:
        rp = subprocess.run(["sh", os.path.join(d, "replay.sh")], capture_output=True, text=True, timeout=2400,
                            env=dict(os.environ, COAL_REPLAY_TIMEOUT=str(int(max(120, 3 * res.host_s)))))
        manifest["replay_identical"] = "replay identical to the recording" in rp.stdout
        manifest["replay_stderr"] = rp.stderr.strip()[-300:]
    except subprocess.TimeoutExpired:
        manifest["replay_identical"] = False
        manifest["replay_stderr"] = "replay.sh did not finish in 2400 s (slot queue plus its own 900 s limit)"


KEEP_BUNDLES = 40


def keep_bundle(bundle, test, result):
    """Copies a failure bundle to a directory that outlives --out and /tmp: $COAL_BUNDLE_DIR (default ~/coal-bundles, "off"
    disables), named <date>-<test>-<seed>, the newest KEEP_BUNDLES kept. A NONDETERMINISM bundle also gets the differing
    output (diff.txt); every run's serial log is in it already (output_run*.log). Returns the new path or ""."""
    root = os.environ.get("COAL_BUNDLE_DIR", os.path.expanduser("~/coal-bundles"))
    if not bundle or root == "off":
        return ""
    seed = result.runs[-1].seed if result.runs else 0
    dest = os.path.join(root, "%s-%s-seed%d" % (time.strftime("%Y%m%d-%H%M%S"), test.id.replace("/", "_"), seed))
    try:
        os.makedirs(root, exist_ok=True)
        shutil.copytree(bundle, dest)
        if result.diff:
            with open(os.path.join(dest, "diff.txt"), "w") as f:
                f.write("%s\n%s\n" % (result.detail, result.diff))
        old = sorted(d for d in os.listdir(root) if os.path.isdir(os.path.join(root, d)))
        for d in old[:-KEEP_BUNDLES]:
            shutil.rmtree(os.path.join(root, d), ignore_errors=True)
    except OSError:
        return ""
    return dest
