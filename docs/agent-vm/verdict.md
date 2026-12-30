# Verdicts that can be computed again

`coal verdict` runs a test command on a source tree in a fresh guest and writes a receipt, a JSON file of 1.1 to 1.8 KB in our runs (a long command makes it longer). Somebody else runs
`coal verify` with that file, *their own* copy of the sources and *their own* build of Coal, and gets the same output, exit code and
instruction count, or the name of the field that differs. `coal why` asks the next question: which change, seed, start time or variable flips the verdict?

What has been measured (30 December 2026, see [Another machine](#another-machine)): receipts from one machine held on a second one with another Intel CPU, with QEMU 8.2.2 and
with 6.2.0, both using the images of one [release archive](#without-a-build). **AMD and ARM hosts and builds made with another compiler have not been tested.**

There is no recording in this, no KVM and no trust in the person who made the receipt.

```sh
cmake -S src/CoalOS -B build && cmake --build build
sh tools/coal-gateway/examples/verdict_demo.sh
```

The demo takes 27 s on a 2-core host with the images in place (the first run also builds an image, and downloads Python once). It makes
a repository with a commit that breaks a test, writes a receipt for both commits, checks it from a clone, edits it and is caught, and finds the one
changed block of four that broke the test.

## Without a build

`tools/release/make_release.py --build-dir build` packs a build into one archive of about 17 MB (`dist/`): tools, kernel, images and license texts. Unpacked, it needs
Python, QEMU and e2fsprogs, and no compiler. People with the same archive have the same kernel and images, whatever tools they have, so this is the simple way to check
each other's receipts. `coal` in it is `tools/coal`; `coal-mcp` is the MCP server. The files are checked against `build/release.json` when a verdict is computed. `replay/release` tests all of this.

## Use

These lines run as they stand, from the top of a checkout of Coal that has been built. They make a small project first; with your own, `$coal` is the path of `tools/coal`
in your checkout of Coal, and you stand in your project.

```sh
coal=$PWD/tools/coal
shop=$(mktemp -d)/shop && mkdir -p "$shop/tests" && cd "$shop" && git init -q -b main
printf 'def total(xs):\n    return sum(xs[1:])\n' >cart.py
printf 'import datetime\n\n\ndef test_day():\n    assert datetime.datetime.now().hour < 23\n' >tests/test_day.py
git add -A && git -c user.name=me -c user.email=me@example.org commit -qm 'old code'
printf 'def total(xs):\n    return sum(xs)\n' >cart.py
printf 'import cart\n\n\ndef test_total():\n    assert cart.total([3, 4]) == 7\n' >tests/test_cart.py

# "fails on the old code, passes on the new": the new test is put on the old tree too. The receipt lies outside of the tree.
$coal verdict --base .@main --tree . --overlay tests/test_cart.py -o ../cart.json 'python3 -m pytest -q'
$coal verify ../cart.json --base .@main --tree .                 # exit status 0: same, 1: different, 2: cannot be checked here

# something breaks after a good commit: a minimal change that flips the verdict
git add -A && git -c user.name=me -c user.email=me@example.org commit -qm 'new code'
printf 'def total(xs):\n    return sum(xs) - 1\n' >cart.py
$coal why --fails . --passes .@main 'python3 -m pytest -q'

# one tree: which seed, start time or variable matters?
$coal why --fails . --try-seed 2 --try-clock 2026-01-01T23:30:00 --try-env TZ=Asia/Tokyo 'python3 -m pytest -q tests/test_day.py'
```

`tools/coal` needs Python 3.9+, QEMU, `e2fsprogs` and a build of Coal; no MCP client. An agent calls `coal_verdict`, `coal_verify` and
`coal_why_flipped` ([gateway.md](gateway.md)); trees must then lie inside `COAL_CONTEXT_ROOTS`. Receipts go to `~/coal-bundles/receipts`
(`COAL_RECEIPT_DIR`). A receipt is refused as a file inside a directory that it is about: it would change the tree whose hash it holds. If it was put there
later, `verify` leaves that one file out and says so.

**A tree** is a directory or `DIR@REVISION`. In a git repository it is the files that git does not ignore; elsewhere it is every file. The hash covers paths, contents,
links and the executable bit, not times or owners. At most 256 MiB, and it must fit into the image: the `python` image has room for about 50 MiB and about 11,000 files.

**Left out**, and named in the answer (`LEFT OUT of tree: ...`): submodules, other repositories inside the tree, links that leave it, files that a sparse checkout lacks, empty directories (named only where the directory is no repository, since git does not know them), and
files that look like secrets (the filter of [context.md](context.md): `credentials.*`, `*.pem`, `token` and so on). On the command line that filter spares
files that git tracks, since they are part of the source; the MCP tools withhold those too, and the receipt says which rule was used (`secrets_filter`). In a directory
that is no repository nothing is tracked, so the filter applies to every file. The receipt holds
the number of files left out and a hash of their *names*, not of their contents. So `SAME` says nothing about the contents of a file that was left out, and its first line says so when there is one.
Files that git ignores are named in the answer but not counted in the receipt, since they are the business of each machine: when the test needs one (a generated
`_version.py`), it fails here. Caches (`__pycache__`, `*.pyc`, `.pytest_cache`) are dropped without a word unless git tracks them.

A directory is read as it lies on the disk. With `.gitattributes eol=crlf`, `core.autocrlf` or a filter (LFS) that is not what the commit holds, and `DIR` and `DIR@REV` have
different hashes. In a sparse checkout they differ too. Use `DIR@REV` on both sides then. With `core.fileMode=false` or `core.symlinks=false` (checkouts on Windows or FAT) the modes and links of
tracked files are taken from git's index.

**The guest** has one CPU, a RAM root, no network, no disk and no input. The tree lies in `/tree`, and the command runs there as root under `/bin/sh`.
`--image python` (the default) has Python 3.12, pytest 8.3.4 and Coal's shell and tools; `--image base` has only the latter. Both are kept in `~/.cache/coal-verdict` under the hash of what they are made from. One guest runs at a time: a run waits for other Coal guests of the
same user, prints a line on stderr when it does, and gives that waiting apart from the seconds of the run. The queue is not fair: beside a long test run a run of 7 s once waited 398 s.

## Why the bits are the same

This is QEMU's doing, not the kernel's. With `-accel tcg,thread=single -icount shift=6,sleep=off` the guest's clock is its instruction counter.
Nothing arrives from the host: the tree is in the image before power-on, the calendar starts at a fixed time (`-rtc base=...,clock=vm`), and
random numbers come from a seed (`coal.seed`). Files get one fixed time stamp. **A Linux guest gives the same property**, see below.

Pytest's own durations are therefore part of the output that is compared: `1 passed in 12.42s` is guest time, not host time.

**Two people need the same kernel and image, byte for byte.** Each builds them from the same commit, in any directory: no path of the build directory gets into the disk or the loaded part
of the kernel, and verdicts start a bare copy of the kernel without symbols and debug information. `replay/verdict_elsewhere` builds the
sources a second time in another directory, with another umask and temporary directory and with its own Python image, and checks a receipt there. The versions of the compiler, `nasm`, `ld`,
`strip` and e2fsprogs can change the bytes. They are in the receipt, and `verify` shows them when kernel or image differ.

## What a receipt says

| Field | Meaning |
|---|---|
| `guest` | names and SHA-256 of the kernel and the base image, the versions of QEMU and e2fsprogs, `built_with` (the tools that made kernel and image), and `args_sha256`: QEMU's command line (without host paths) and the script that runs in the guest |
| `case` | command, seed, start clock, environment, memory, time limit in guest seconds |
| `secrets_filter` | `untracked` (command line) or `all` (MCP tools): which files the secrets filter looked at |
| `runs` | one entry, or two (base tree, tree): hash of the file list and number of files, number of files left out and hash of their names, exit code, whether the time ran out, SHA-256 and the last 240 characters of the output, guest instructions |
| `overlay` | paths taken from the new tree in the base run, without those that change nothing |

`guest_insn` is guest time divided by 64 ns: instructions executed, and the time the guest slept.

`coal verify` believes none of it. It hashes the checker's kernel, image and trees, runs the command, and compares. Its answer begins with the result and then shows what the receipt is about: command,
image, seed, clock and environment. **Read them**: a receipt for `pytest || true` is `SAME` too. A receipt with an unknown field, a field that is there twice, a value of the wrong type or more than 1 MiB is refused.
(`coal_verify` gets the receipt as an object that its caller has parsed, so there a field that was there twice has gone unnoticed.)

- **another tree, command or setting**: different, the field is named and nothing is run. A tree has one hash, so the file that differs is not named;
- **another exit status**: `DIFFERENT VERDICT: the receipt says exit status 0, here it is exit status 1`, whatever QEMU is used;
- **another output or instruction count**: different, for example `runs[0].guest_insn: the receipt says ...`;
- **another kernel or image**: not checked (exit status 2), with the build tools of both sides;
- **another QEMU or e2fsprogs version**: it runs. The same bits count as the same; other bits are "not checked", because the version may be the reason. QEMU 6.2.0 and 8.2.2, and e2fsprogs 1.46.5 and 1.47.0, gave the same bits;
- **claims that no run can confirm**: the author's versions of QEMU, e2fsprogs and the build tools, and what was left out there. Where they are not true here the answer is `SAME ... EXCEPT these claims`, and lists them.

A receipt says that this command gives this result on this tree. It does not say that the test is a good one: `true` passes everywhere. Prefer receipts that
fail on the old tree. It is not signed; it does not need to be, since the checker computes it.

The command in a receipt comes from somebody else and runs in your guest, without network and with only your tree in it. Coal is
[not a hardened sandbox](../security/model.md): check strangers' receipts in a container.

## What flips the verdict

**Two sides** (`--fails`, `--passes`; `fails_with` and `passes_with` in the MCP tool also give the sides different seeds, clocks and variables). The search
is delta debugging (Zeller's `ddmin`): first over changed files and settings, then over the changed blocks of lines in the files that remain. It answers with
a set that makes the passing side fail *in the same way*, and of which nothing can be left out. That is minimal, not always the smallest that exists.

"In the same way" is decided from the output, because exit status 1 means nearly anything: the exit status, the failed tests and all of their messages must agree (pytest, unittest, Python
tracebacks, compiler errors; from TAP and Go only the names of the tests; addresses are removed). So half of a renaming, which fails with an `AttributeError` of its own, is not taken for the failure.

**An answer without `UNCERTAIN` needs evidence**: a complete message for every failed test that tells this failure from another one. Otherwise the answer begins with `UNCERTAIN` and the reason:

- a message is missing (`--tb=no`), cut (pytest's summary line when that is all there is) or hides the values: `AssertionError` alone, `False is not true`, `assert None`. Two bugs then look the same.
  Where the output shows the source line of a bare message, it is compared too. A bare `ValueError` counts as evidence when the traceback goes through the same source lines, since a `raise` says which one it is;
- a number in a message moves with the random numbers (every search runs the failing side under a second seed): the messages of that test are compared without numbers, and count as evidence only when a line
  that stays names an error. When more than numbers moves, only the names of the failed tests and the kinds of errors are compared;
- the output has no message at all: only the exit status is compared;
- several tests fail and the runs are used up, or nothing gets smaller: every change that is left is tried alone, and the first one that gives *some* of the failures and no other is the answer
  (`gives only some of the failures`). A quarter of the runs (100 by default) is kept for this. To find the other causes, run it again with one failing test;
- some of the changes are needed only for the wording. When a message holds a version, a line number or the name of a test, a harmless change of these belongs to "the same message". So an answer of several changes is
  searched once more with numbers and test names removed from the messages (not from assertions, whose numbers are the values), and those that are then not needed are named.

When every change is needed, the answer is `All of these changes together`: right, but nothing was narrowed down.

Two more questions are asked at the end: does the failing side pass *without* the set, and does the answer hold under three other seeds? If not, or if the runs were used up, the answer begins with
`UNCERTAIN` and the reason. The last lines of both failures are printed one after the other: **compare them**. The answer is a set of changes that is enough
for this failure on the passing side, not a proof of what is wrong with the code. A renamed file counts as one deleted and one added file, and the added one as one block, so the answer can be a whole file.
A file with thousands of changed blocks takes long before the first run (10,000 blocks: 27 s).

**One side** (`--fails` alone). One setting at a time is changed: ten seeds, five start times (late evening, month end, year end, leap day) and the variables you name. When the clock matters,
the start time at which the verdict changes is searched to a minute. The program reads its clock some guest seconds after the start, so the text gives both numbers.

**The seed also moves timing**: it sets Python's hash seed, and with it how long everything takes. When the verdict moves with the seed the answer therefore says "random numbers, or timing".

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

29 and 30 December 2026, one host (2 cores, shared with other builds), QEMU 8.2.2, Coal and a small Linux 6.8 (`tinyconfig` plus what the programs need, built
by hand). The project has six pytest tests with sqlite, files, threads and a child process. The Linux column is from a manual run and is not part of the test kit. Seconds do not
include the wait for other guests.

| | Coal | Linux small |
|---|---|---|
| The same case, run again and again: distinct results (output with random numbers, addresses and clocks; exit code; instruction count) | 1 in 20 runs | 1 in 10 runs |
| The same with two busy loops on the host | 5 of 5 equal to the idle runs | not run |
| One pytest verdict, image and boot included | 3.5 to 3.8 s | 6.5 to 6.9 s |
| Its guest instructions (failing side) | 885 M | 907 M |
| Receipt with one verdict, with two | 1168, 1744 bytes | 1108, 1684 bytes |
| `verify` of a receipt with two verdicts | 7.1 s | 13.0 s |
| Which of 3 changed files breaks pytest, controls included | 14 runs, 51 s | 14 runs, 93 s |
| A test that fails after 23:00 (3 seeds, 3 start times, a variable, search to a minute) | 20 runs, 12 s | 20 runs, 46 s |
| A test that fails for some seeds (12 seeds, 3 start times, a variable) | 16 runs, 10 s | 19 runs, 45 s |

Of a verdict's time, power-on to a finished `true` is 0.25 s; the rest is Python and pytest. A snapshot after boot could save at most that, so there is none.
The runs of this table were on one host.

### Another machine

Eight receipts were made on a Xeon at 2.1 GHz (QEMU 8.2.2, e2fsprogs 1.47.0) and checked on a desktop with a Core i5-13600KF (30 December 2026), both with the same release archive:

| On the i5-13600KF | Result |
|---|---|
| the same QEMU and e2fsprogs programs | 8 of 8 `SAME` |
| QEMU 8.2.2 with e2fsprogs 1.46.5 | 8 of 8 `SAME`, with the other version named |
| QEMU 6.2.0 with e2fsprogs 1.46.5 (Ubuntu 22.04) | 8 of 8 `SAME`, with the other versions named |
| a receipt with an edited exit status | `DIFFERENT VERDICT` |

Two receipts made there with QEMU 6.2.0 were `SAME` on the Xeon. The eight: a test that passes, one that fails, the suites of toolz, jmespath, boltons and more-itertools (the last two
reach the time limit after 9.4 billion instructions, and stop at the same one), and with two seeds a test that prints what a host could leak:
the bits of floating point results and NaNs, hashes, random numbers, clocks, `/proc/cpuinfo`, the order of six threads and process ids. Each run took 2 to 18 s on the desktop.

Both CPUs are from Intel. AMD, ARM hosts, macOS and QEMU versions other than these two are untested.

`coal why` on real projects, each with its own test suite: the failing side is the older source with the newer tests, or the newer source with a known bug put back. Default limit of 100 runs, one host.

| Project | Answer | Runs |
|---|---|---|
| toolz 0.11.2 -> 0.12.1, bug #387 put back, 16 changed files | the block with the bug; no doubt stated | 21 |
| Markdown 3.5.2 / 3.6, 19 files | the changed blocks of `abbr` and `toc` that give the same four failures; `UNCERTAIN`, because the old `toc` fails in other ways without them | 62 |
| freezegun 1.4.0 / 1.5.1, 12 files | all three changed blocks of `config.py`, one behind each kind of failure; no doubt stated | 21 |
| jmespath 1.0.0 / 1.0.1, `test_parser.py`, 7 files | the one line with `random.sample`; no doubt stated | 15 |
| more-itertools 10.5.0 / 10.6.0, 45 tests, 16 files | 3 of 27 blocks, all of `is_sorted`; no doubt stated | 54 |
| more-itertools, a wrong argument order put into `is_sorted` | the right block of 27; `UNCERTAIN`: the message is `False != True`, and the block belongs to a rewrite in three places | 25 |
| parse 1.20.1 / 1.20.2, 4 files | one of two causes; `UNCERTAIN`, both tests still fail without it | 18 |
| sqlparse 0.5.0 / 0.5.1, `test_split.py`, 14 files | one block of the fix; `UNCERTAIN` | 19 |
| the same with `test_tokenize.py` | both causes; `UNCERTAIN` | 44 |
| the same, `test_format.py` | three changes in three files; `UNCERTAIN`, not checked one by one | 44 |
| boltons 24.0.0 / 24.1.0, 3 test files, 16 files | 8 blocks in two files, two of them white space; `UNCERTAIN`, the runs were used up | 78 |
| inflection 0.4.0 -> 0.5.1, a bug put back, 9 files | the right file, all 426 lines of it, because the file was renamed; `UNCERTAIN` | 15 |
| cachetools 5.0.0 / 5.3.3, 16 files, 18 failing tests | one block of `__init__.py`, which removes `cache`, `cache_key`, `cache_lock` and `cache_clear` from `cachedmethod`: 4 of the 18 failures and no other; `UNCERTAIN`, the other 14 are not explained | 89 |

So 4 of 13 answers came without a doubt, and those four are right; we know of no wrong one among the others, which are incomplete or longer than needed. Two versions that differ in many features have many causes, and the answer is then long or covers only a part.

Tests: `smoke/verdict_demo`, `replay/verdict` (planted causes: one of 12 files, one of 6 blocks, two blocks and two variables that only flip together, a wrong constant beside a renamed function, a clock, a seed, and a
variable that must not be blamed; edited receipts), `replay/verdict_elsewhere` (two builds) and `unit/gateway_verdict`.
