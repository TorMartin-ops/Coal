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

The guest boots from a RAM root made of the build's pristine disk image (`disk.pristine.img`, never the `disk.img` that a VM
writes to; a build directory without it is refused) plus the inputs (no host block device: QEMU 8.2.2's
`blkreplay` hangs). The command is `/cmd.sh`, started by init like a test (`coal.test=`). A bundle replays only against
the kernel and disk image it was recorded with; `coal_replay` refuses another build instead of replaying it wrongly.

The manifest holds the `key` of the run, which the guest's result line must carry (`coal.key`, [virtio.md](virtio.md)): a result
line that the command prints itself is output like any other. The replay uses the same key, so its bytes are the same. A bundle
without a key (made before December 2026) is refused with that reason.

The exit status does not rest on the key, which the maker of a bundle knows. Init also gives it to the kernel, which takes it
from PID 1 only and writes it to QEMU's debug console (port 0xE9, `result.log`): nothing the command runs can write there, short of a bug in the kernel. A replay takes the
exit status from there, reports a second line with the key as a difference, and refuses a bundle that brings its own `/sbin/init`.

Guest paths of inputs are absolute, in their shortest form and without control characters; anything else is refused when a
bundle is recorded and when it is replayed (the paths go into a `debugfs` script on the host). An input's data is read only
from the bundle's own `inputs/` directory, never through a link.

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

What a session replay compares: the whole console, byte for byte (kernel log and audit lines), and every field of every step
(next section). When the recording ends, the
gateway first cross-checks the guest's hashes against what it saw on the link (so a bug in either side shows at once),
then replays the bundle once; a bundle that does not replay is kept with an `error` in its manifest.

## What the manifest claims

The recording is evidence of itself only. The manifest beside it is text that anybody can edit, so a replay compares what it says
and reports an edit as DIFFERS with the name of the field (`tools/coal-gateway/coal_gateway/claims.py`):

- Refused before anything runs: another kernel, disk image, snapshot, clock shift or set of guest options.
- Compared with the bundle's own inputs and recorded console, also before anything runs: the command and input files of a single
  command, seed, time limit, the manifest of a context mount. The kernel prints the options it was started with when it runs a test or a recording.
- Compared with the replay: exit code, output, guest time and root image of a single command. For a session: which requests the guest received and
  in which order, and for each step the command, exit code, stdout and stderr as the agent saw them (also when cut short), working directory, sizes, hashes, clock,
  paths, modes, contents and job numbers. QEMU writes the guest's half of the link again during a replay, so agentd's own answers are there to compare with.
- A field that the replay does not know (`env`, say) is a difference. A second result line for one request, printed by a program in
  the guest, is one too, also at the end of a recording.
- Cannot be checked, and named in the result (`not_checked`): `created`, `parent`, `snapshot_hello`, the notes of the recorder, the `seed` of a branch,
  `qemu_icount_at_poweroff`, and of a mounted directory its name on the host and what was denied, skipped and fetched. The number of its entries, files and
  bytes is counted again from the stored manifest of the mount.

A request that failed is kept as a step with its `error`. Of one that the host stopped waiting for, `not_checked` gives the guest's own answer, if there is one. Bundles made before December 2026 name another kernel and disk image than the
current ones and are refused for that; with their own build they are held to the same rules.

This makes the manifest as good as the recording, not better.

### A bundle from somebody else

"Identical" for a single command means: this command, with these input files, on your kernel and your disk image, printed this output and ended with
this exit status, in a run that your own QEMU has just gone through instruction by instruction. It does not mean:

- that the command tests what it says. The output is whatever the program printed. The maker chose the command and every input file, and
  an input may replace a program of the image, `/bin/sh` too: read `command`, `files` and the files in `inputs/`.
- that it happened then, there, or by chance. The maker chose the seed and can write `rr.bin` by hand, and with it what the guest's clock said and
  when interrupts came. `created` is not checked.
- the same strength for a session. There, exit codes and output come from `agentd` over a serial port. A command in the session runs as root like `agentd`,
  and can end it and answer in its place. A replay shows what came over the link, not who sent it.

Replaying gives the bundle's files to `debugfs` and its `rr.bin` to QEMU: do not replay a bundle from somebody you do not trust outside a sandbox.

Test: `coaltest replay/sessions` records five steps (one reads the clock, one writes a file a later step reads, one fails),
replays ten times and requires equal console hashes, step hashes and instruction counts; it also checks that a bundle of
another kernel, or recorded with other guest options, is refused.

## Limits

- A single-command bundle (`coal_record_run`) and a session both run in a fresh RAM-root guest; the link is serial, 12
  bytes per credit, so large inputs are slow to send. Step output is hashed in full but the manifest keeps what the agent
  returned (head and tail, as usual).
- File reads, listings and waits for a job are not steps: they leave an audit line with their id and clock, and the manifest says nothing of them.
- No network, no persistent disk: the root is in RAM and gone afterwards.
- Branches of a finished session are `coal_session_fork` (below); `coal_fork` forks the running VM (see [fork.md](fork.md)).

## Branches of a recorded session (`coal_session_fork`)

`coal_session_fork(bundle, after_step)` makes a snapshot of a finished session's guest as it was after a step; `coal_session_start
snapshot=<sha256>` starts a child from it, and every child is its own recording. A child's bundle holds `parent`
(`{bundle, after_step}`), `snapshot_sha256` and only its own steps; it replays alone (QEMU `-incoming` the same snapshot,
`rr=replay`, no host). The snapshot lives in `<bundle root>/snapshots/<sha256>.bin`, shared by siblings (about 5 MB: the
stream holds only the pages the guest touched); replay checks its hash and refuses a missing or changed one. Snapshots no kept
bundle names are removed after a day.

What was tried, in order (QEMU 8.2.2):

1. A snapshot of the existing (non-icount) vmfork VM does not load into an rr VM: the record/replay VM has the RAM root and
   the icount/rr devices, so the device and RAM layout of the stream differs.
2. Migrating out of an rr VM is not possible: `migrate` from a recording VM kills QEMU (assertion `replay_save_clock:
   replay_mutex_locked`), and from a replaying VM stopped with `replay-break icount=N` too (`replay_read_clock`, same
   assertion). So "parent paused at a step boundary" cannot be snapshotted.
3. What works: a VM with `-icount shift=6,sleep=on` and no log ("base"), a snapshot from it, and a child `-incoming` that
   snapshot with `rr=record` (the guest starts by itself when the load ends; the host connects the link first, `wait=on`).
   The replay with the same `-incoming` and `rr=replay` reproduces the child's console byte for byte.

So the fork path is: re-execute the parent's steps (up to `after_step`) in a base VM, take the snapshot, quit. That is a
second execution, not the recorded one, so it is checked: the guest's audit lines of the re-execution (every field except the
request ids and the guest clock) must equal the parent's audit stream up to that step, otherwise `coal_session_fork` refuses. Uploads
are re-run from the content kept in the manifest (`content_b64` of an `fs.write` step; older bundles without it cannot be
forked). Jobs are re-run too, but a job that ends at a different moment gives a different audit order and is refused: fork
after the jobs have ended. What a child inherits is the re-execution's state, not the parent's bit for bit; the audit
equality is the evidence that it is the same state for everything the guest reported.

`replay/branches` forks a parent after step 2, records two children with different steps, replays each alone five times and
compares console and audit stream; the children do not see each other's writes or the parent's later step.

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
   log holds where the replay expects a write) was not traced: the evidence is the change in failure rate (a red-first test could not be made: with the old order, connecting after a
   delay, 2 of 14 full-length recordings and 1 of 28 short ones did not replay, with `wait=on` none of at least 16; the
   `Session(late_connect=seconds)` hook reproduces the old order, but it fails only some of the time, so it is a measurement, not
   a regression test), and every
   recording is still verified by an immediate replay (`end()` fails and keeps the bundle if it does not replay).

4. A recording did not replay when the host was busy (three busy-loop processes on two cores: 12 of 16 short sessions failed;
   none with an idle host; also `replay/branches` and `replay/sessions` in a CI run next to other test jobs). Cause, shown with
   gdb on a running QEMU: the failing recordings called `qemu_chr_fe_add_watch` from the 16550 transmit path (the passing ones
   never did). QEMU's serial device writes the guest's output to its chardev one byte at a time; a unix stream socket charges
   each of those writes as a buffer of its own (the send buffer holds a few hundred unread bytes), so a reader that is late by
   one JSON reply makes the write fail with EAGAIN. The device then retries from a main-loop watch when the host drains the
   socket, at a host-time dependent point that record/replay does not log, and the replay's next character write comes at a
   different place ("Missing character write event"). The link of a recorded session is now a pair of FIFOs (`-serial
   pipe:DIR/link`, `link.in` host to guest, `link.out` guest to host), whose capacity is raised to 1 MiB before QEMU starts
   (`transport.make_pipe_link`): small writes merge, so a reader would have to be a megabyte behind. The same 4-exec session:
   0 of 24 failures with six busy-loop processes. `replay/load_sessions` (16 sessions), `replay/load_run_bundles` and
   `replay/load_branches` run under three nice-19 burners (`tools/harness/under_load.py`) and need 0 failures. Replays and
   fork base VMs still use the unix socket (nothing is written to a replayed link that matters; the base VM is not recorded).
   Limit: not impossible, only a megabyte away; a host reader that stalls for that much output would fail the same way.

### Replays of a branch that stopped (fixed)

A replay of a child sometimes stood still for good: guest in HLT, 0 % CPU, the instruction count at the snapshot's own value. The cause is one timer in
the snapshot (read in the source of 8.2.2, `accel/tcg/icount-common.c`, `util/qemu-timer.c`, `replay/`, and in the logs):

- While an icount guest is idle, QEMU keeps a timer on the host's clock that moves the guest clock to its next timer ("warp"). The base VM is idle when
  the snapshot is taken, so the snapshot nearly always holds that timer armed, with at most 1 ms to go.
- The loaded child is held (`-S`) until our `cont`. Its clock stands still, so the timer stays just short of due, and every turn of QEMU's main loop runs the
  timers and logs one checkpoint and two clock readings. How many sets the log gets is up to the host: 131 to 4790 in the held recordings kept on this machine.
- After the `cont` either the main loop or the vCPU gets to the timer first. When it was the main loop, the log has the reading that makes the timer due
  directly behind those sets.
- A replay takes one set per turn. If its own wait has more turns than the recording's had, it reads on into that reading and fires the timer
  while the guest is not running. QEMU then drops the warp without reading the clock for it. That reading is the next event in the log, no timer is left to
  take it, and the main loop and the vCPU wait for each other (seen with gdb: the log stands at that reading, right behind the one that fired the timer).

So the recording was sound but could be replayed only by a QEMU that was held for a shorter time than the recorded one. That is why the same bundle stopped once and
replayed the next time, and why a busy host mattered. `fork_session` now takes the timer out of the snapshot (`recorder._disarm_warp_timer`,
16 bytes); QEMU arms it again when the guest runs, and nothing is logged while a child is held. `replay/branches` checks that in the log of every child.
Snapshots made before keep the timer: fork again.

Until 26 December 2026 a child was started by QEMU itself at the end of the load, with a very short wait: replays that were held then stopped for the same
reason. Recordings and replays from a snapshot are both held now (`"start": "cont"` in the manifest); bundles that do not say so are tried both ways.

As a net for what we have not seen, `replay_session` reads the instruction count every
5 s; if it has not moved for 90 s it kills QEMU and replays again, up to 3 attempts, and reports the number of restarts
(`stalls` in the result, a line in the tool text, `replay_stalls` in the manifest of a session it verified, and a line in the
output of `replay/mcp_fork`). If all attempts stall the replay is reported as failed. `unit/gateway_replay_stall` tests the
watchdog only. The replay code on main has no watchdog, so a stalled replay there waits for its 900 s limit and fails.

`replay/session_jobs` covers jobs and is part of the CI profile. Bundle size: `~/coal-bundles` keeps at most 50 bundles and
`COAL_BUNDLE_MAX_MB` (default 1024) of them, newest first.
