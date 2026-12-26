# Coal and Docker as an agent sandbox, measured

One run on 22 December 2026, with Coal's `main` of 21 December (`d8553a1`). Nothing merged since then is in these numbers. The benchmark program is not in this
repository yet, so you cannot repeat the run from here.

- Host: Intel Core i5-13600KF, 20 CPUs, Linux 6.6.87 in WSL2, 8 GB. Coal under KVM, nested inside WSL2, one virtual CPU, 512 MiB.
- Docker Desktop 28.0.1 (runc, overlay2), no limit on CPUs or memory. "Docker API" starts every command through the Engine API.
  "Docker + agent" keeps one agent process running in the container and talks to it, as Coal does; it is the fairer comparison.
- Both ran the same Ubuntu programs on the Django 4.2 source tree (6,725 files). Median of 10 runs, 50 calls for the per-call rows.

| | Coal | Docker + agent | Docker API |
|---|---:|---:|---:|
| Start until the first answer | **190 ms** | 385 ms | 277 ms |
| Start 10 at once | **293 ms** | 702 ms | 1.16 s |
| Run `true` in `/bin/sh` | **0.54 ms** | 0.81 ms | 25.9 ms |
| Copy a sandbox with the tree in it | **161 ms** | 3.57 s | 3.14 s |
| 10 copies at once | **538 ms** | 3.74 s | 5.07 s |
| `git diff --stat` after edits | **55 ms** | 149 ms | 112 ms |
| `git status` after edits | 28.6 ms | 28.1 ms | 82.5 ms |
| `find` over the tree | 48.2 ms | **21.4 ms** | 163 ms |
| Unpack the tree | 806 ms | **463 ms** | 518 ms |
| `cp -a` of the tree | 3.08 s | **678 ms** | 817 ms |
| Write a 1 KiB file | 1.28 ms | **0.53 ms** | 4.86 ms |
| Host memory, one idle sandbox | 62.9 MiB | **6.6 MiB** | 0.6 MiB |
| Host memory, 50 idle sandboxes | 1,844 MiB | **315 MiB** | 18.8 MiB |

In short: Coal starts, answers and copies faster; Docker unpacks and copies file trees faster and needs far less memory.

What to keep in mind:

- A copy in Coal is the whole running machine, with its memory and processes. Docker's is a commit and a new container: files only.
- The Docker memory figures leave out the Docker daemon, its helper processes and Docker Desktop's own VM.
- Nested KVM makes Coal slower than on bare metal, and Docker Desktop is slower per call than Docker on Linux. Neither was measured.
- Coal had one CPU and Docker all 20.
- Coal's disk was in the host's memory (tmpfs) and Docker's was on its disk.
- Changes since then target the file and memory rows ([changelog](../src/CoalOS/CHANGELOG.md)). They have been measured one by one, not in this comparison.
