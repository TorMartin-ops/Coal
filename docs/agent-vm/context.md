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

## Recorded sessions

`Session.mount_context()` (and `coal_context_mount` with a session open) records the mount as a step. The chunk bytes reach the guest over the recorded
link, so a replay needs no host and no CAS. The bundle has `context-<name>.json` (the manifest), `context` in the manifest (root_id, counts,
`fetched` paths and bytes), and the guest's audit stream carries the root hash. Forking a session that mounted context is refused for now.

`replay/context` builds a small project (shell tools; the session guest has no compiler) from a mounted directory and asserts the fetched set
equals the files the build touched, that secrets are absent, that a three-chunk file arrives byte for byte, and that three replays with the host gone are identical.

## Not built yet

Per-chunk fill on read/mmap (a stub is fetched whole at open), prefetch, `coal_context_diff`/`apply`, fork of sessions with mounts (re-run from the stored
manifest), CAS encryption, FastCDC, a real FUSE-like filesystem, a mount in a non-recorded VM through the same tool is wired but untested.
