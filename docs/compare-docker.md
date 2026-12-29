# Coal and Docker as an agent sandbox, measured

One run on 29 December 2026, with Coal's `main` of 26 December (`227cf59`). Nothing merged since then is in these numbers. The benchmark program is not in this
repository yet, so you cannot repeat the run from here.

- Host: Intel Core i5-13600KF, 20 CPUs, Linux 6.6.87 in WSL2, 8 GB. Coal under KVM, nested inside WSL2, one virtual CPU, 512 MiB.
- Docker Desktop 28.0.1 (runc, overlay2), no limit on CPUs or memory. "Docker API" starts every command through the Engine API.
  "Docker + agent" keeps one agent process running in the container and talks to it, as Coal does; it is the fairer comparison.
- Both ran the same Ubuntu programs on the Django 4.2 source tree (6,725 files). Median of 10 runs, 50 calls for the per-call rows.

| | Coal (`microvm`, the default) | Coal (`pc`) | Docker + agent | Docker API |
|---|---:|---:|---:|---:|
| Start until the first answer | **121 ms** | 178 ms | 222 ms | 149 ms |
| Start 10 at once | **140 ms** | 263 ms | 340 ms | 225 ms |
| Run `true` in `/bin/sh` | **0.43 ms** | 0.44 ms | 0.79 ms | 22.4 ms |
| Copy a sandbox with the tree in it | **118 ms** | 143 ms | 1.98 s | 2.02 s |
| 10 copies at once | **425 ms** | 464 ms | 2.23 s | 2.32 s |
| 40 agent steps (view, edit, run) | **165 ms** | 159 ms | 188 ms | 1.35 s |
| `git diff --stat` after edits | **48.4 ms** | 47.9 ms | 52.5 ms | 106 ms |
| `git status` after edits | **22.3 ms** | 22.2 ms | 25.4 ms | 74.8 ms |
| `find` over the tree | **15.2 ms** | 14.6 ms | 20.3 ms | 70.9 ms |
| `rg` over the tree | 37.8 ms | 37.5 ms | **14.3 ms** | 62.7 ms |
| Unpack the tree | 542 ms | 537 ms | **410 ms** | 471 ms |
| `cp -a` of the tree | 1.16 s | 1.01 s | **619 ms** | 669 ms |
| Write a 1 KiB file | 0.43 ms | 0.40 ms | 0.42 ms | 3.50 ms |
| Host memory, one idle sandbox | 33.4 MiB | 60.6 MiB | 6.8 MiB | **0.7 MiB** |
| Host memory, 50 idle sandboxes | 1,192 MiB | 1,769 MiB | 315 MiB | **18.9 MiB** |

In short: Coal starts and copies much faster and is a little faster per command; Docker unpacks, copies and searches file trees faster and needs a quarter
of the memory or less. A 1 KiB write is a draw.

On the same machine a week earlier (`d8553a1`) `cp -a` took 3.08 s, unpacking 806 ms, `find` 48.2 ms and a 1 KiB write 1.28 ms. Docker's own times moved too
between the two runs, by up to 40 % (a start with an agent: 385 ms, then 222 ms), so do not read small differences as real.

What to keep in mind:

- A copy in Coal is the whole running machine, with its memory and processes. Docker's is a commit and a new container: files only.
- The Docker memory figures leave out the Docker daemon, its helper processes and Docker Desktop's own VM.
- Nested KVM makes Coal slower than on bare metal, and Docker Desktop is slower per call than Docker on Linux. Neither was measured.
- Coal had one CPU and Docker all 20.
- Coal's disk was in the host's memory (tmpfs) and Docker's was on its disk.
- The `microvm` column comes from a second run a few minutes after the others. Its `cp -a` varied more than the rest.
- More CPUs make Coal slower at file work: with four, unpacking took 5.9 s ([limits](limits.md)). Leave it at one.
