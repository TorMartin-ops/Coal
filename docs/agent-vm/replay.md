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

## Limits (v1)

- The command cannot talk to the host while it runs: QEMU 8.2.2 does not record the agent link in a usable way. With the
  virtio console the input is not logged, so a replay hangs waiting for it; with the legacy serial port the input is
  logged but trickles in (seconds per frame) in record mode. A recorded session therefore cannot be interactive yet, and a
  step is one whole command.
- No network, no persistent disk: the root is in RAM and gone afterwards.
- Not connected to `coal_fork`; see the design for how a branch becomes a snapshot plus recorded steps.
