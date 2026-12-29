# Whole-VM snapshot, restore and fork

An agent can save the whole VM (memory, CPU, devices and disk), come back to exactly that state later, or make N copies of
it at once and try N things in parallel. Implemented in `tools/coal-gateway/coal_gateway/vmfork.py` on QEMU (TCG);
the guest side is written for Firecracker as well (same hooks, see "Firecracker later").

## Tools

| Tool | What it does |
|------|--------------|
| `coal_boot forkable=true` | Boots a VM whose RAM lives in a file and whose disk is a qcow2 overlay. Also `COAL_FORKABLE=1`. |
| `coal_snapshot NAME` | A forkable VM is saved whole and goes on running. Any other VM saves its disk only, as before. |
| `coal_restore NAME` | A whole-VM snapshot resumes with its processes and memory, on the QEMU machine (`microvm` or `pc`) it was made on. A disk snapshot replaces the disk and reboots, as before. |
| `coal_fork n [pause_parent]` | Starts n children (1 to 64) from the VM as it is now. The parent runs on; with `pause_parent` it stays paused until the branch ends (a little faster, no RAM copy). Returns one `workspace_id` per child and the timings. Pass a child's `workspace_id` to fork that child again (nested branches). |
| `coal_branch_commit child` | The named child becomes the VM; the parent and the other children are discarded. |
| `coal_branch_abort` | All children are discarded (and a paused parent runs again). |

Every tool takes `workspace_id`; naming a child sends the call to that child. The children have their own workspace ids
(`<parent>-f1`, `<parent>-f2`, ...; a child of the first one is `<parent>-f1-f1`). To keep a grandchild, commit it into its parent
(`coal_branch_commit child=<parent>-f1-f2 workspace_id=<parent>-f1`), then commit that child. `coal_status` shows generation, forkable and the open children.

## How it works

1. **Freeze.** The guest is told to `sync` and the parent is paused (QMP `stop`). From before the `sync` until the state is
   written the gateway sends nothing else to agentd, so a transfer that is going on waits and no copy begins with half a
   request. Then the disk is switched to a new
   overlay layer (`blockdev-snapshot-sync`; the old layer is now read-only) and QEMU writes the device state to a file
   (`migrate` to `exec:cat > state`). RAM is not in that stream: the RAM is a `memory-backend-file` on `/dev/shm`
   (`x-ignore-shared`), so the RAM file is the memory. If the parent is to run on, that file is first copied sparsely
   (only the pages the guest has touched) and the children map the copy; the parent then resumes. With `pause_parent`
   the children map the parent's own file and the parent stays stopped, because it would otherwise change their memory.
2. **Children.** Each child is a new QEMU started with `-S -incoming defer`: its disk is its own qcow2 overlay on the
   frozen layer, its RAM is the parent's RAM file. QEMU 8.2 maps a file-backed RAM block `MAP_SHARED` (and the
   migration code needs it to be shared to skip the RAM stream), which would let children write into each other's
   memory. A small `LD_PRELOAD` shim (compiled once into `~/.cache/coal-gateway`) turns that one mapping into
   `MAP_PRIVATE`. Before a child runs, the gateway reads in `/proc/PID/maps` that it did, and refuses the child if not (a shim that the
   loader could not load is ignored silently). The host then shares every page copy-on-write: a child pays only for the pages it touches.
3. **Notify.** After a child is running, the gateway writes through agentd (no agentd change): fresh host entropy to
   `/dev/urandom`, and `generation unix_s unix_ns` to `/dev/vmgen`. The guest reseeds the kernel RNG, bumps its
   generation (`/proc/vmgen`: `generation N`, `restores M`), and steps the realtime clock to the host's time.
4. **End of branch.** `commit` kills the other children and the parent's QEMU and adopts the child (the parent's
   work directory stays, because the child's disk chain reads through it). `abort` kills the children and, if the
   parent was paused, resumes it and re-notifies it, so its clock catches up. A branch that nobody touches for
   `COAL_FORK_IDLE_S` seconds (default 1800, 0 turns it off) is aborted by the gateway, so an agent that went away does
   not leave a paused VM and its children behind.
5. **Nested branches.** A child is a forkable VM like any other: `coal_fork` with its `workspace_id` freezes it (its RAM is
   private to it, so its state file carries the whole RAM stream, which costs a little more than the parent's case) and
   starts grandchildren. Ending the outer branch ends everything inside it, and committing a child that is paused for a branch of its own lets it run again.
   A commit or an abort waits for a fork, snapshot or restore that is going on inside a child. Committing a grandchild into a child makes it that child.

**What an agent has going.** A background job runs on in every copy and its handle (`j4f2a9c07-3`) holds there. A job
started after the fork has a handle that only its own VM takes, although agentd counts on from the same number in all of them. Mounted host directories follow
([context.md](context.md)). A fork that fails leaves the parent running.

**Leftovers.** Every work directory carries an `owner` file (gateway pid and start time). A gateway that boots a VM first
removes the directories under `/dev/shm` named `coal-*` whose owner no longer exists (and kills a QEMU still running from
one); a directory with no owner file goes after ten minutes.

`coal_snapshot` of a forkable VM does the same freeze, copies the RAM file sparsely to
`<build>/vmsnap/NAME/`, flattens the disk (`qemu-img convert`) and resumes the VM. `coal_restore` starts a new QEMU
from that directory and replaces the running VM.

## Guest interface

- `/proc/vmgen`: `generation N` (how many restores/forks this VM image has been through) and `restores M`.
- The time page that every process has mapped read-only (`struct vdso_data` in `kernel/cpu/vdso_abi.h`) carries the
  same number in `vm_generation`; `coal_vm_generation()` reads it with one load and no system call. A program with its own
  random generator keeps the value it saw when it seeded and reseeds when it changes. Only `getrandom()` and `/dev/urandom`
  are safe without that: they are mixed with fresh host entropy at every clone. Python's `random`, glibc's `rand()`, a
  TLS library's cached state and so on are not (no hook exists in them to call; a hook is cheap only where the program is ours).
- `/dev/vmgen` (root only): write `"<generation> <unix_s> <unix_ns>"`. Sets the generation, steps the realtime clock
  (monotonic time keeps running) and republishes the vdso clock page. The kernel logs `vmgen: restored: generation N`.
- Writes to `/dev/urandom` are mixed into the kernel RNG pool.

## Numbers

TCG on a shared host (4 vCPU class, load scale 1.3 to 1.5), QEMU 8.2.2, guest 512 MB with a CPython 3.12 process
holding a 24 MB buffer, one more CPython process running. Produced by `coaltest fork/bench`
(`tools/harness/fork_test.py --bench`, also written to `<build>/fork-bench.txt`). One run per row, so treat the
last digit as noise.

| children | fork total | pause + state | ready, median / max per child | host PSS, all QEMUs together | PSS per child |
|---------:|-----------:|--------------:|------------------------------:|-----------------------------:|--------------:|
| 1  | 0.15 s | 0.04 s | 0.11 s / 0.11 s | 78 MB  | 33.0 MB |
| 4  | 0.25 s | 0.03 s | 0.17 s / 0.20 s | 136 MB | 24.8 MB |
| 16 | 0.85 s | 0.04 s | 0.59 s / 0.71 s | 357 MB | 20.2 MB |

- "ready" is from the child's QEMU being started to agentd answering and the clone notification being applied.
  "total" is from `coal_fork` to the last child ready.
- The parent's resident set is 60 MB. Memory per extra child, from 4 to 16 children: (357 - 136) / 12 = about 18 MB.
  Most of that is the QEMU process itself (TCG code cache, device models, its own heap), not guest pages: the guest
  pages that are not written stay shared. A VM booted from scratch costs the full 60 MB resident.
- Time per child grows with the number of children because this host runs all the children's startup on the same
  few cores; one child starting alone takes 0.11 s.
- Restore from a warm whole-VM snapshot to agentd answering: 0.12 s, against a cold boot to agentd of 1.26 s
  (1.4 s on the default image). Saving the snapshot took 0.22 s.
- The 24 MB buffer in the parent is zero-filled and may not have been touched page by page; the resident number
  (60 MB) is the better guide to how much guest memory is really in use.

## Tests

`coaltest fork/vm` (29 checks): a state is written in RAM (`/tmp`), on disk (`/var`) and in a background process;
four children fork, each sees all three; each writes a different file and sees only its own; kernel random numbers differ
across children; the clone generation is 1; clocks are within 30 s of the host; commit makes one child the VM; abort
discards the children's writes and the parent runs again; snapshot, change, restore brings back RAM and disk and bumps the
generation. The run is deterministic apart from timing. `coaltest fork/mcp` forks through the tools, as an agent does: as tasks, with a job, a mount
and a file on its way, copies of copies, and forks that fail.

## Limits

- One open branch per VM (`coal_fork` while one is open is refused); children can have their own, nested.
- Forking with the parent running copies the touched part of its RAM (tens of milliseconds for a small guest, growing
  with the guest's resident memory); `pause_parent` avoids that and holds the parent still instead.
- Only a VM booted with `forkable=true`, and it needs the virtio block device. Writes to the disk then go to an overlay;
  they do not reach `disk.img` (a whole-VM snapshot flattens its own copy).
- User-space random generators are copied with the process: a Python `random.Random` seeded before the fork gives the
  same numbers in every child. Programs must reseed after a fork, or read `/dev/urandom`.
- Network connections through the user-mode network (slirp) are not preserved: established TCP connections break in the
  children. The agentd link is re-established. Time-sensitive guest software sees a clock step at the clone.
- The shim is a workaround for QEMU 8.2 (no mapped-ram, and ignore-shared needs a shared block). It needs gcc once.
- The whole family runs under the parent's admission slot, so n children do not wait for n slots; their total
  host load is the family's.
- Snapshots are tied to the devices and the kernel they were taken with; restore under a different build is not supported. Of the
  stored QEMU command line only the known device arguments are used. The program, the paths, the network mode (`COAL_NET`) and
  `COAL_QEMU_ARGS` are those of the gateway that restores, so a snapshot taken with an open network comes back restricted in a
  restricted gateway. A snapshot with other devices than this gateway gives is refused, and the message names the setting.
- Host-side data (the RAM file on `/dev/shm`, the children's overlays) is removed on shutdown; a gateway that is killed
  can leave directories named `coal-*` in `/dev/shm`.

## Firecracker later

The guest hooks (`/dev/vmgen`, `/proc/vmgen`, RNG mixing, clock step) and the notification through agentd are
independent of QEMU. Firecracker snapshots (memory file plus VM state, restored with a private file mapping) map onto
steps 1 and 2; only `vmfork.py` would change, and the shim would not be needed.
