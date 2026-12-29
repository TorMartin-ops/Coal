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
| (f) node 22 (official glibc build, 109 MB stripped): fs (streams, symlinks, truncate, cp), child_process (exec, spawn, fork with IPC), http on loopback (GET, 100 KB POST, parallel requests), worker_threads (workerData, SharedArrayBuffer and Atomics), zlib, crypto, timers | green | nothing: it ran unchanged on the page cache work (V8 maps its heap and code, the 109 MB binary is mapped, not copied); needs a 320 MB image and 512 MB of guest memory | `distro/node` |
| (g) cargo 1.97 build --offline: a crate with a path dependency, threads, std::fs, run, `cargo test`; rustc (158 MB driver, 199 MB LLVM) mapped from the page cache, linking with cc and ld.bfd | green | `ioctl(FIONBIO)` on pipes and files (Rust's std reads a child's stdout and stderr with it); in the kit, `strip` must not touch the toolchain (it breaks libLLVM's segment layout) and the link needs the libm/libdl/libpthread stubs, `ld.bfd` and `-fuse-ld=bfd`; 1.2 GB image, 1 GB of guest memory, 168 s of guest time | `distro/cargo` |
| (h) host names through glibc: `getent`, python `getaddrinfo` and `urllib`, `git ls-remote git://`, answers over UDP and TCP from a stub DNS server on 127.0.0.1 in the guest | green | `setsockopt(IP_RECVERR)`, without which the resolver gives up, and `sendmmsg`; no Ubuntu program could look up a name before | `distro/dns` |
| (i) changing users: `runuser` and `su` (PAM), `setpriv`, `capsh`, python `initgroups` and `subprocess(user=, extra_groups=)` | green | `getgroups`, `setgroups`, `capget`, `capset`, the capability operations of `prctl`; supplementary groups in file permissions; `setrlimit` on the limits that PAM sets | `distro/privs` |
| (j) PostgreSQL 16 as an unprivileged user: initdb, start, queries, stop, start again, a killed server and its recovery | green | System V shared memory; `runuser`; `sh -c -- COMMAND`, which is how glibc starts the shell of `popen` | `distro/postgres` |

The scripts of (h) to (j) need a machine of their own (port 53, `/etc/passwd`), so they are compared with output that Linux gave
(`tools/testkit/guest/distro/w_*.expected`), not with a run on the host.

Differences that are the host file system's and not the kernel's are kept out of the scripts: directory sizes (4096 on ext4,
the entry count on tmpfs), dates of directories, process ids.

## Kernel features added for these workloads

- `/dev/fd/N`, `/dev/stdin|stdout|stderr`, `/proc/self/fd/N` and `/proc/<own pid>/fd/N`: open (a file is reopened by its path with its own offset,
  a pipe or socket shares the description), stat, lstat (a symbolic link), access, readlink (`pipe:[ino]`, `socket:[ino]`, `anon_inode:[kind]`, or the path).
- `/proc/self/fd` directory listing.
- `st_ino` and `st_dev` for files without an inode (pipes, sockets, eventfd).
