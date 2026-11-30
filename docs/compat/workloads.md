# Real-workload compatibility

Each workload runs real Ubuntu 24.04 binaries (dynamically linked against glibc, copied with their ldd closure into the guest
image by `tools/testkit/testkit/distro_suite.py`; the SHA-256 of every staged file is in the cached `manifest.json`) and its
output is compared with the same script run by the host's bash. Run with `coaltest distro`.

| Workload | Status | What was missing | Test |
|---|---|---|---|
| (a) bash: pipes, subshells, redirections, traps, background jobs, wait, coproc, fifo | green | opening `/dev/fd/N` and `/proc/self/fd/N` (process substitution); distinct `st_ino` for pipes (GNU diff treated two pipes as the same file) | `distro/bash` |
| (b) coreutils: ls -lR, sort, find, tar, gzip, sed, awk, grep -r, cp, mv, du, stat | green | (process substitution, as above) | `distro/coreutils` |
| (c) git init/add/commit/log/diff/branch/merge, local clone | green | extended attributes (tmpfs): get/set/list/remove, syscalls 188-199 | `distro/git` |
| (d) gcc multi-file project, make -j2 | green | page-table publication race fixed (CAS in `next_table`) | `distro/gcc` |
| (e) python3 (glibc): unittest, sqlite3, subprocess, threading, multiprocessing (fork Pool, Queue, Value, Pipe, Array; spawn), sockets, ctypes | green | the read hook for shared file mappings was quadratic in the mappings, so once a multiprocessing semaphore existed every exec and read crawled (looked like a hang); image mtimes are the build epoch, so the staged `.pyc` files are stamped to match | `distro/python` |
| (f) node: fs, child_process, http on loopback, worker_threads | not started | | |
| (g) cargo build --offline | not started | | |

Differences that are the host file system's and not the kernel's are kept out of the scripts: directory sizes (4096 on ext4,
the entry count on tmpfs), dates of directories, process ids.

## Kernel features added for these workloads

- `/dev/fd/N`, `/dev/stdin|stdout|stderr`, `/proc/self/fd/N` and `/proc/<own pid>/fd/N`: open (a file is reopened by its path with its own offset,
  a pipe or socket shares the description), stat, lstat (a symbolic link), access, readlink (`pipe:[ino]`, `socket:[ino]`, `anon_inode:[kind]`, or the path).
- `/proc/self/fd` directory listing.
- `st_ino` and `st_dev` for files without an inode (pipes, sockets, eventfd).
