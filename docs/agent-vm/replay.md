# Replay bundles

`coal_record_run` runs a shell command in a fresh guest under QEMU record/replay and keeps a bundle; `coal_replay` runs
the bundle again and checks that the output, the exit code and the guest instruction count are identical. First slice of
the design in `reports/replay_bundles.md` (mode A: RAM root).

## What a bundle is

`~/coal-bundles/sessions/<date>-<id>/` (override with `COAL_BUNDLE_DIR`; the newest 50 are kept):

| File | Content |
|------|---------|
| `manifest.json` | format, command, seed, memory, kernel and disk SHA-256, the inputs with their hashes, and the result: exit code, guest time in ns, guest instructions, SHA-256 of the whole serial output, the command's output |
| `rr.bin` | the QEMU record/replay log |
| `inputs/NN.bin` | the script and every file that was put into the root image |
| `record/serial.log` | the serial output of the recording |

The guest boots from a RAM root made of the build's pristine disk image plus the inputs (no host block device: QEMU 8.2.2's
`blkreplay` hangs). The command is `/cmd.sh`, started by init like a test (`coal.test=`). A bundle replays only against
the kernel and disk image it was recorded with; `coal_replay` refuses another build instead of replaying it wrongly.

## What it proves

`coaltest replay/run_bundles` records five commands (clock reads, `/dev/urandom`, a sleep, an input file, a non-zero exit),
replays each twice and requires the serial output to be byte-identical and the guest time (instruction count times the
clock's ns per instruction) to be equal. It passes ten times in a row. Two recordings of the same command are not
identical (host timing reaches the guest while recording); one recording always replays to the same bytes.

## Instruction count

`coal_record_run` and `coal_replay` report the guest's instruction count: in icount mode the guest clock is the
instruction counter (`guest_ns >> shift`), and init reads it when the command ends. It is exact and the same on every
replay; the replay asserts it equal. QEMU's own counter at power-off (`query-replay`, kept in the manifest as
`qemu_icount_at_poweroff`) is informational only: after the guest's power-off request the vCPU runs on for up to one
translation block (about 15000 instructions) before the main loop pauses it, so that reading differs by one block between
replays of the same log (for example 9402697 and 9417512). Every recording is verified by an immediate replay when it
is made.

## Sessions (several steps over the agent link)

`coal_session_start`, `coal_session_run` (any number of times), `coal_session_end` record a guest while an agent talks to it
step by step; `coal_session_replay` (or `coal_replay`) replays the bundle with no host at all.

How the link is made recordable (QEMU 8.2.2):

- The virtio console input is not written to the record log, so the session uses the second serial port (COM2), whose
  input is. A recorded input byte is queued as an event and delivered at the next virtual timer, ignoring the 8250's
  16-byte FIFO, so unpaced frames overflow it. Two guest-side options fix that and are part of the manifest:
  `agentd.credit=1` makes agentd send a credit event as it drains its receive buffer, and the gateway transport sends at
  most the credited bytes (12 at a time) before it waits for the next one. A recording therefore does not depend on host
  timing. `coal.rr=1` makes the kernel timer fire every 1 ms of guest time, so queued input is delivered within a
  millisecond instead of at a rare checkpoint. The tick changes guest timing relative to a normal run, so the bundle
  records `session_args` and `rr_tick_ms`, and a replay with other options is refused.
- The guest keeps the audit: with `agentd.credit=1`, agentd writes one `@@AGENTD` line to the console for every request
  and, for an exec, an `exec.done` line with the step id, the exit code, the byte counts of stdout and stderr, the sha256
  of the command, of stdout and of stderr, and `ns`, the guest clock at the end of the step. In icount mode the clock is
  the instruction counter shifted (`ns >> shift` is the instruction count, kept per step as `end_insn`).

What a session replay compares: the whole console, byte for byte (kernel log and audit lines), and for every step the
audit line against the manifest (command hash, exit code, sizes, output hashes, clock). When the recording ends, the
gateway first cross-checks the guest's hashes against what it saw on the link (so a bug in either side shows at once),
then replays the bundle once; a bundle that does not replay is kept with an `error` in its manifest.

Test: `coaltest replay/sessions` records five steps (one reads the clock, one writes a file a later step reads, one fails),
replays ten times and requires equal console hashes, step hashes and instruction counts; it also checks that a bundle of
another kernel, or recorded with other guest options, is refused.

## Limits

- A single-command bundle (`coal_record_run`) and a session both run in a fresh RAM-root guest; the link is serial, 12
  bytes per credit, so large inputs are slow to send. Step output is hashed in full but the manifest keeps what the agent
  returned (head and tail, as usual).
- Only exec steps are verified by hash for now; other agent operations (file reads and writes) leave an audit line with
  their id and clock but no result hash.
- No network, no persistent disk: the root is in RAM and gone afterwards.
- Not connected to `coal_fork` yet; see the design note below.

## Branches and sessions (design, not built)

A branch (`coal_fork`) is a copy of a running VM; its start state is a snapshot (RAM, devices, disk layer). A recorded
branch would be that snapshot plus the steps recorded after it:

1. Record-replay in QEMU starts from a snapshot taken with `-icount ... rr=record,rrsnapshot=NAME`, with the
   snapshot in a qcow2 image on the VM's own disk; but the snapshot has to be taken by the same QEMU, not loaded from a
   migration file, and fork children are started with `-incoming`. So the first version does not record a fork child
   itself: the bundle holds the parent's snapshot reference (a content hash of the migration stream and disk layers) and
   a replay re-creates the child by the same load, then records from there.
2. The open question is whether `-incoming` plus `rr=record` is accepted by QEMU 8.2.2 (record must start from a defined
   state; with a migration load the icount at load is not part of the log). The experiment is a record of a single step
   after a load and a replay from the same load; if QEMU refuses, the fallback is a chain of single-step bundles whose
   start state is the previous step's snapshot (every step re-records from a snapshot, each bundle verifies the one
   before by its end-state hash).
3. Manifest: `parent: {snapshot_sha256, disk_layers}`, `steps: [...]` as above. `coal_branch_commit` of a recorded child
   would keep the bundle as the history of the new VM; abort discards it.

Not decided: whether a bundle needs the parent snapshot to be kept alive (a pinned snapshot store with a size limit).

## Three problems of recorded sessions (fixed)

Background jobs in a recorded session (`spawn`, `job.signal`, `job.wait`) first stalled the link or made the replay stop with
"Missing character write event in the replay log". Both were host-side, not the kernel's serial path or QEMU:

1. The agent client held its lock while a send waited for the guest's credit, and its reader thread needs that lock for every
   event and response. A `job.exit` event that reached the host before the credit (it is queued ahead of it on the link) blocked
   the reader, the credit behind it was never read, and the send timed out after 120 s. Writes now have their own lock
   (`AgentClient.wlock`); `unit/gateway_credit` replays that order and was red before the fix. Found by tracing COM2 in the guest
   (UART IRQ, ring, agentd poll/read): the guest had read every byte and sent its credit; the host's receive log ended before it.
2. `Session.end` killed QEMU when the QMP `quit` command raised (QEMU closes the socket as it quits) instead of waiting for it to
   finish, which cut the rr log short; the replay then ran out of recorded character writes. It now waits; `unit/gateway_session_quit`.

3. A recording sometimes did not replay: the replay stopped with "Missing character write event in the replay log" after a few
   steps (2 of about 8 recordings, and once in a CI pair, where the two runs of `replay/sessions` had different verdicts, which
   the kit reports as NONDETERMINISM). The host used to connect to the link socket about a second after QEMU started, i.e. at an
   arbitrary point of the guest's boot, where the connection is an event QEMU's record log orders against the guest's serial
   output. Now the link chardev is created with `wait=on` while recording (QEMU does not start the guest before the host has
   connected) and the host waits for agentd's hello before its first request (input sent earlier is lost: the kernel resets the
   UART). Ten recordings in a row replayed; before, about one in five did not. The mechanism inside QEMU (which event the
   log holds where the replay expects a write) was not traced: the evidence is the change in failure rate, and every
   recording is still verified by an immediate replay (`end()` fails and keeps the bundle if it does not replay).

`replay/session_jobs` covers jobs and is part of the CI profile. Bundle size: `~/coal-bundles` keeps at most 50 bundles and
`COAL_BUNDLE_MAX_MB` (default 1024) of them, newest first.
