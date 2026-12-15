# Demo: record, replay and fork an agent session

This is a five-minute run (a minute or two on a quiet host, with the build included). It shows what Coal is for:
a real program runs in the guest, the whole session is recorded, a second guest replays it and ends with the same output and the same
instruction count, and the session is forked into two branches that go different ways.

Everything below is run by one script, from a clean clone:

```sh
tools/demo/demo.sh
```

Needs the build tools from the README (CMake, NASM, GCC, `grub-mkrescue`, `xorriso`, `mtools`, `dosfstools`), QEMU, git, gcc and Python 3.9+.
The script checks for them and says which is missing. It writes only under `build/` and into the test kit's image cache (`~/.cache/coal-testkit`).
Exit status 0 means every check below passed; any other status means the demo did not work.

## What the script does

| Step | Script | What happens |
|---|---|---|
| 0. Build | `cmake`, `tools/demo/make_root.py` | Builds the kernel and the user programs. Then builds a 200 MiB guest root: Coal's base disk plus the host's own `bash`, coreutils, `git` and `gcc`, copied with their shared libraries (the same tree builder `coaltest distro` uses). |
| 1. Record | `coal_session_start`, `coal_session_write`, `coal_session_run`, `coal_session_end` | A fresh guest boots under QEMU record/replay. The script writes a C file into it, then runs three steps over the agent link: `git init` and one commit; `gcc` compiles the C file and the program runs; the commit id and a checksum of the binary are printed. `coal_session_end` stops the guest and replays the recording once on the spot. |
| 2. Replay | `coal_session_replay` | A new guest is started from the log alone. The host takes no part. The replay compares the whole console byte for byte, and for every step the command hash, the exit code, the output hashes and the instruction count. |
| 3. Fork | `coal_session_fork`, `coal_session_start` with a snapshot | The finished session is forked after its last step. Two children start from that point. Branch A appends to `a.txt` and commits; branch B adds `b.txt` and commits. Each child is recorded and replayed on its own. |
| 4. Replay the branches | `coal_session_replay` | Each branch replays alone from its own log. |

## What you should see

The output is long; these are the lines that matter. The commit ids do not change from run to run: the script fixes the author, the dates and the file contents. The instruction counts do: two runs of the same build gave 178302312 and 178322540. Within one run, the recording and its replays agree exactly.

Step 1, the program ran in the guest:

```
hello from a C program built in the guest
```

The recording was verified at once:

```
session recorded and replayed identically: 4 steps, 178322540 instructions
```

Step 2, a separate replay reaches the same instruction count:

```
session replay identical: 4 steps, last step ended at instruction 178322540
ok   the replay ends at the recorded instruction count (178322540)
```

Step 3, two branches from one parent. Both history lists contain the parent commit `f497fbd`; each has its own commit on top:

```
-- branch A                       -- branch B
9b95042 branch A                  7b50f69 branch B
f497fbd base                      f497fbd base
```

Each branch's history holds only its own commit: both children start from the same snapshot, and each has its own recording.

Step 4, each branch replays alone:

```
session replay identical: 1 steps, last step ended at instruction 209731755
```

The last line of the script is `demo: all checks passed`.

## Measured run time

One full run from a clean `build/` directory (no previous build, image cache warm) took 59 s on a 2-core host with the QEMU TCG
accelerator: the build about 30 s of that, then the script prints the time of each phase: closing the recording (with its first replay) 5 s, the explicit replay 5 s, the fork 4 s, each branch 2 to 3 s. A second run, after a partial rebuild and on a busier host (other jobs shared the 2 cores), took 94 s: the fork took 21 s and each branch replay 8 s. Budget a few minutes. The first
run on a new machine also builds the guest root image, which adds a few seconds. These are single runs, not averages.

## What the demo does not show

- The guest has no network and no disk: a recorded session runs in a RAM root and is gone afterwards. Only the recording is kept (in `build/demo-bundles` here, in `~/coal-bundles` by default).
- A branch is made by running the parent's steps again in a plain VM and taking a snapshot; the fork is refused if the guest's audit lines of that second run differ from the recorded ones ([replay.md](agent-vm/replay.md)). Two recordings of the same steps are not identical to each other, because host timing reaches the guest while it records. One recording always replays to the same bytes.
- Sessions with a host directory mounted as context cannot be forked yet.
- A replay needs the same kernel and disk image that made the recording and refuses another build.
- Speed: see [limits.md](limits.md).

## Doing it by hand

`tools/coal-gateway/examples/quickstart.py` is the smallest MCP session (boot, run `uname`, shut down). `tools/demo/demo_session.py` is the
demo's client; it shows the tool calls with their arguments. The tools are described in [gateway.md](agent-vm/gateway.md); the
recording and fork design in [replay.md](agent-vm/replay.md) and [fork.md](agent-vm/fork.md).
