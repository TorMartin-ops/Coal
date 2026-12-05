# Context sync: host directories in the agent VM

`coal_context_mount(path, name)` makes a directory of the host appear in the guest as `/ctx/<name>`. The tree is there at once
(names, sizes, modes, symlinks); a file's data is fetched from the host when something opens it, and verified in the guest.
Design and reasoning: reports/context_sync.md; this page is what is built.

## Host (`tools/coal-gateway/coal_gateway/context.py`)

* Roots: only directories inside `COAL_CONTEXT_ROOTS` (a path list) can be mounted; the realpath of the request must lie inside one.
* `scan()` builds the manifest: sorted entries (dir, file with fixed 64 KiB chunk sha256 list, symlink). Symlinks are never
  followed; a symlink is kept only if it is relative and resolves inside the root. Names with tab/newline or that are not UTF-8,
  special files, files over 512 MiB and anything unreadable are skipped and counted.
* Secrets are denied by default and not listed at all: `.env*`, `*.pem`, `*.key`, `id_rsa*`/`id_ed25519*`, `.ssh/`, `.aws/`, `.gnupg/`, `.kube/`,
  `.netrc`, `.npmrc`, `.git-credentials`, `credentials*`, `secrets*`, `*.kdbx`, `.git/config`, ... `allow=[...]` re-admits ordinary patterns
  (`.env.example`), never key material.
* The manifest text is `coal-ctx-1\n` followed by one line per entry: `type<TAB>octal mode<TAB>size<TAB>path<TAB>target<TAB>chunk,chunk`.
  `root_id` is the sha256 of that text; the guest hashes what it received and refuses a mismatch.
* CAS: a chunk is read from the host file when first asked for, checked against the manifest hash (a file that changed since the
  scan is refused, not served), and cached in `~/coal-context/cas/<sha[:2]>/<sha>` (`COAL_CONTEXT_CAS`). Nothing writes to the host tree.

## Guest

* Kernel: a tmpfs regular file can be a lazy stub (`/dev/ctxfs`, `kernel/fs/tmpfs/ctxfs.c`): size and mode are final, there is no data. `open()` of a stub
  (except `O_WRONLY|O_TRUNC`) queues a request and sleeps until agentd has filled the file; `stat`, `ls`, `find` never fetch.
* agentd (`ctx.begin`, `ctx.add`, `ctx.end`, `ctx.data`, `ctx.status`): creates the tree on a tmpfs at `/ctx`, serves the kernel's requests by sending
  `ctx.need` events (one per chunk, at most 8 in flight per file), and accepts a `ctx.data` chunk only if its sha256 is one that was asked for.
  60 s without data fails the open with EIO. Every completed file leaves a `ctx.fetch` audit line (sha256 of the path, size); the mount leaves `ctx.mounted root=`.
* Writes (builds, edits) go to the guest's tmpfs and stay there. Write-back to the host is a separate explicit step (diff/apply: not built yet).

## Refusals, vanished agents, signals

* The host answers a chunk it will not serve (the file changed since the mount, is outside the root, cannot be read) with `ctx.refuse`
  (sha256, a one-word reason, an errno). agentd fails the waiting opens at once: `ESTALE` for a changed file, `EIO` otherwise, and leaves a
  `ctx.refused path=<sha256 of path> reason=` audit line. No 60 s wait. 60 s without any answer remains the last resort (`ctx.fetch.bad reason=timeout`).
* `/dev/ctxfs` is root-only and counts its open descriptions. When the last one closes (agentd exited, crashed, was killed) every open that waits fails
  with EIO and queued requests are dropped; a stub opened while no agent is running fails at once. init restarts agentd; the mounts' tree stays, but its
  lazy files stay unreadable until the mount is made again (the agent's tables are gone).
* The kernel wait in `open()` is interruptible: a signal ends it (EINTR) and the request stays queued.
* Manifest lines carry the host's mtime, set on the stubs: `git status` and `make` compare times and sizes, so they do not open files. Mounting a tree that
  has `.git` writes a guest `/etc/gitconfig` with `core.checkStat = minimal`, `core.trustctime = false` (git otherwise compares inode and uid
  and would read every file).

## Live, on a distro root (`distro/context`)

A running VM on the distro image (bash, coreutils, git, gcc, make, python3.12 and its standard library) mounts a project of about 1230 files / 8.7 MB:
a C program with a Makefile, 120 docs, a Python test dir, pytest and its dependencies vendored from the host, and a git repository. Results of the last
run: `git status` (clean) fetched 6 files / 57 KB (only `.git/*`); `make` with the distro gcc built and ran the program (12 files in all); `python3 -m pytest` passed
(123 of 1229 files, 1.8 of 8.7 MB, 109 of 463 vendored files); a guest write is seen by guest git and not by the host; a changed chunk is refused at once; a
process blocked in open() dies of SIGTERM; agentd killed in the middle of a fetch leaves no sleeping task. Not recordable (the distro root is a disk, and record/replay
of disks hangs); `replay/context` covers replay with shell tools.

## Recorded sessions

`Session.mount_context()` (and `coal_context_mount` with a session open) records the mount as a step. The chunk bytes reach the guest over the recorded
link, so a replay needs no host and no CAS. The bundle has `context-<name>.json` (the manifest), `context` in the manifest (root_id, counts,
`fetched` paths and bytes), and the guest's audit stream carries the root hash. Forking a session that mounted context is refused for now.

`replay/context` builds a small project (shell tools; the session guest has no compiler) from a mounted directory and asserts the fetched set
equals the files the build touched, that secrets are absent, that a three-chunk file arrives byte for byte, and that three replays with the host gone are identical.

## Not built yet

Per-chunk fill on read/mmap (a stub is fetched whole at open), prefetch, `coal_context_diff`/`apply`, fork of sessions with mounts (re-run from the stored
manifest), CAS encryption, FastCDC, a real FUSE-like filesystem, a mount in a non-recorded VM through the same tool is wired but untested.
