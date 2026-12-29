# Verdicts that anyone can compute again

`coal verdict` runs a test command on a source tree in a fresh guest and writes a receipt, a JSON file of 1.0 to 1.6 KB. Somebody else runs
`coal verify` with that file and *their own* copy of the sources, and gets the same output, exit code and instruction count, or the name of
what differs. `coal why` asks the next question: which change, seed, start time or variable flips the verdict?

There is no recording in this, no KVM and no trust in the person who made the receipt.

```sh
cmake -S src/CoalOS -B build && cmake --build build
sh tools/coal-gateway/examples/verdict_demo.sh
```

The demo takes 26 s on a 2-core host with the images in place (the first run also builds an image, and downloads Python once). It makes
a repository with a commit that breaks a test, writes a receipt for both commits, checks it from a clone, edits it and is caught, and finds the one
changed block of four that broke the test.

## Use

```sh
# "fails on the old code, passes on the new": the new test is put on the old tree too
tools/coal verdict --base .@main --tree . --overlay tests/test_cart.py -o cart.json 'python3 -m pytest -q'
tools/coal verify cart.json --base .@main --tree .               # exit status 0: same, 1: different, 2: cannot be checked here
tools/coal why --fails . --passes .@main 'python3 -m pytest -q'  # the smallest change that flips it
tools/coal why --fails . --try-env TZ=Asia/Tokyo 'python3 -m pytest -q tests/test_day.py'      # one tree: which setting matters?
```

`tools/coal` needs Python 3.9+, QEMU, `e2fsprogs` and a build of Coal; no MCP client. An agent calls `coal_verdict`, `coal_verify` and
`coal_why_flipped` ([gateway.md](gateway.md)); trees must then lie inside `COAL_CONTEXT_ROOTS`. Receipts go to `~/coal-bundles/receipts`
(`COAL_RECEIPT_DIR`).

**A tree** is a directory or `DIR@REVISION`. In a git repository it is the files that git does not ignore; elsewhere it is every file. Caches
(`__pycache__`, `.pytest_cache`), links that leave the tree and what the secrets filter of [context.md](context.md) withholds are left out. The hash covers paths, contents,
links and the executable bit, not times or owners. At most 256 MiB, and it must fit into the image (about 50 MiB are free in `python`).

**The guest** has one CPU, a RAM root, no network, no disk and no input. The tree lies in `/tree`, and the command runs there as root under `/bin/sh`.
`--image python` (the default) has Python 3.12, pytest 8.3.4 and Coal's shell and tools; `--image base` has only the latter. Both are kept in `~/.cache/coal-verdict` under the hash of what they are made from.

## Why the bits are the same

This is QEMU's doing, not the kernel's. With `-accel tcg,thread=single -icount shift=6,sleep=off` the guest's clock is its instruction counter.
Nothing arrives from the host: the tree is in the image before power-on, the calendar starts at a fixed time (`-rtc base=...,clock=vm`), and
random numbers come from a seed (`coal.seed`). Files get one fixed time stamp. **A Linux guest gives the same property**, see below.

Pytest's own durations are therefore part of the output that is compared: `1 passed in 12.42s` is guest time, the same everywhere.

## What a receipt says

| Field | Meaning |
|---|---|
| `guest` | names and SHA-256 of the kernel and the base image, the QEMU version, and `args_sha256`: QEMU's command line (without host paths) and the script that runs in the guest |
| `case` | command, seed, start clock, environment, memory, time limit in guest seconds |
| `runs` | one entry, or two (base tree, tree): hash of the file list and number of files, exit code, whether the time ran out, SHA-256 and the last 240 characters of the output, guest instructions |
| `overlay` | paths taken from the new tree in the base run |

`guest_insn` is guest time divided by 64 ns: instructions executed, and the time the guest slept.

`coal verify` believes none of it. It hashes the checker's kernel, image and trees, runs the command, and compares every field; an unknown field is refused. What it answers:

- **another tree, command or setting**: different, the field is named and nothing is run. A tree has one hash, so the file that differs is not named;
- **another result**: different, for example `runs[0].exit_code: the receipt says 0, here it is 1`;
- **another kernel or image**: not checked (exit status 2). Both people need the same build. A build is meant to give the same bytes everywhere, but that has not been tested on a second machine;
- **another QEMU version**: it runs. The same bits count as the same; other bits are "not checked", because QEMU may be the reason.

A receipt says that this command gives this result on this tree. It does not say that the test is a good one: `true` passes everywhere. Read the command, and prefer receipts that
fail on the old tree. It is not signed; it does not need to be, since the checker computes it.

The command in a receipt comes from somebody else and runs in your guest, without network and with only your tree in it. Coal is
[not a hardened sandbox](../security/model.md): check strangers' receipts in a container.

## What flips the verdict

**Two sides** (`--fails`, `--passes`; `fails_with` and `passes_with` in the MCP tool also give the sides different seeds, clocks and variables). The search
is delta debugging (Zeller's `ddmin`): first over changed files and settings, then over the changed blocks of lines in the files that remain. It answers with
a set that makes the passing side fail with the same exit code, and of which nothing can be left out. That is minimal, not always the smallest that exists. Mixtures that fail with
another exit code (a half-applied rename, say) are counted apart. Two more questions are asked at the end: does the failing side pass *without* the set (if not, there is a second problem), and
does the answer hold under three other seeds?

**One side** (`--fails` alone). One setting at a time is changed: ten seeds, five start times (late evening, month end, year end, leap day) and the variables you name. When the clock matters,
the start time at which the verdict changes is searched to a minute. The program reads its clock some guest seconds after the start, so the text gives both numbers.

**Chance is not a cause.** For a test that depends on random numbers any change may move the verdict, and with one run per question that looks like
a cause. So a clock, a variable or a code change that flips the verdict is run again under three other seeds, and is called chance when it does not hold there. A test that fails half of the time
passes this control by luck in about 1 case of 64.

**Not covered:**

- **thread orders**, beyond what a seed, the clock or a code change happens to move. One input gives one schedule. A test that passes for ten seeds may still have a race, and nothing here searches for it;
- **the network**: the guest has none, so a test that needs it fails on both sides;
- **your machine**: the guest is an emulated CPU without a second core, and Coal lacks some system calls ([limits](../limits.md)). A failure that needs Linux, a real clock speed or two cores may not appear;
- time limits inside tests: a guest second is 15.6 million instructions, so a test that waits at most one second for a computation can fail here and pass elsewhere.

## Another kernel: Linux

The guest is a parameter. A JSON file names a kernel, an image and a command line, and both `tools/coal` commands and the search work on it:

```json
{"name": "linux-6.8", "kernel": "vmlinuz", "image": "rootfs.cpio", "format": "cpio", "init": "init.sh",
 "append": "console=ttyS0 quiet panic=-1 rdinit=/coal-init"}
```

```sh
tools/coal verdict --guest linux.json --tree . 'python3 -m pytest -q'
```

`image` is an uncompressed initramfs with your programs; the tree is appended as a second archive. `init` becomes PID 1: [init.sh](../../tools/coal-gateway/examples/linux_guest/init.sh) shows what it does
(run `/coal-verdict.sh`, print the result line, power off). Coal ships no Linux kernel or image. With `"format": "ext2"` and no `append` or `init` the file describes a Coal guest with an image of your own.
Linux mixes its command line and the calendar into its random numbers, so there a start time is also a new draw; the control with other seeds matters more. Under Linux the program could read the key of the result line
from PID 1's memory, which Coal's kernel prevents, so on Linux a hostile test can forge its exit code; it then does so for every checker alike.

## Measured

29 December 2026, one host (2 cores, shared with other builds), QEMU 8.2.2, Coal and a small Linux 6.8 (`tinyconfig` plus what the programs need, built
by hand). The project has six pytest tests with sqlite, files, threads and a child process. The Linux rows are from a manual run and are not part of the test kit.

| | Coal | Linux small |
|---|---|---|
| The same case, run again and again: distinct results (output with random numbers, addresses and clocks; exit code; instruction count) | 1 in 20 runs | 1 in 10 runs |
| The same with two busy loops on the host | 5 of 5 equal to the idle runs | not run |
| One pytest verdict, image and boot included | 4.2 to 4.3 s | 6.8 to 7.0 s |
| Its guest instructions (failing side) | 884 M | 908 M |
| Receipt with one verdict, with two | 1124, 1509 bytes | 1146, 1531 bytes |
| `verify` of a receipt with two verdicts | 8.2 s | 13.9 s |
| Which of 3 changed files breaks pytest, controls included | 13 runs, 54 s | 13 runs, 97 s |
| A test that fails after 23:00 (3 seeds, 3 start times, a variable, search to a minute) | 22 runs, 21 s | 22 runs, 61 s |
| A test that fails for some seeds (12 seeds, 3 start times, a variable) | 15 runs, 11 s | 15 runs, 39 s |

Of a verdict's time, power-on to a finished `true` is 0.25 s; the rest is Python and pytest. A snapshot after boot could save at most that, so there is none.
All runs were on one host: the same bits on another CPU model are expected (TCG emulates its own) but **have not been tested**.

Tests: `smoke/verdict_demo`, `replay/verdict` (planted causes: one of 12 files, one of 6 blocks, two blocks and two variables that only flip together, a clock, a seed, and a variable that must
not be blamed; edited receipts) and `unit/gateway_verdict`.
