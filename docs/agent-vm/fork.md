# Whole-VM snapshot, restore and fork

An agent can save the whole VM (memory, CPU, devices and disk), come back to exactly that state later, or make N copies of
it at once and try N things in parallel. Implemented in `tools/coal-gateway/coal_gateway/vmfork.py` on QEMU (TCG);
the guest side is written for Firecracker as well (same hooks, see "Firecracker later").

## Tools

| Tool | What it does |
|------|--------------|
| `coal_boot forkable=true` | Boots a VM whose RAM lives in a file and whose disk is a qcow2 overlay. Also `COAL_FORKABLE=1`. |
| `coal_snapshot NAME` | A forkable VM is saved whole and goes on running. Any other VM saves its disk only, as before. |
| `coal_restore NAME` | A whole-VM snapshot resumes with its processes and memory. A disk snapshot replaces the disk and reboots, as before. |
| `coal_fork n` | Pauses the VM and starts n children (1 to 64). Returns one `workspace_id` per child and the timings. |
| `coal_branch_commit child` | The named child becomes the VM; the parent and the other children are discarded. |
| `coal_branch_abort` | All children are discarded and the parent runs again. |

Every tool takes `workspace_id`; naming a child sends the call to that child. The children have their own workspace ids
(`<parent>-f1`, `<parent>-f2`, ...). `coal_status` shows generation, forkable and the open children.

## How it works

1. **Freeze.** The parent is paused (QMP `stop`), the guest has been told to `sync`, the disk is switched to a new
   overlay layer (`blockdev-snapshot-sync`; the old layer is now read-only) and QEMU writes the device state to a file
   (`migrate` to `exec:cat > state`). RAM is not in that stream: the RAM is a `memory-backend-file` on `/dev/shm`
   (`x-ignore-shared`), so the RAM file is the memory.
2. **Children.** Each child is a new QEMU started with `-S -incoming defer`: its disk is its own qcow2 overlay on the
   frozen layer, its RAM is the parent's RAM file. QEMU 8.2 maps a file-backed RAM block `MAP_SHARED` (and the
   migration code needs it to be shared to skip the RAM stream), which would let children write into each other's
   memory. A small `LD_PRELOAD` shim (compiled once into `~/.cache/coal-gateway`) turns that one mapping into
   `MAP_PRIVATE`. The host then shares every page copy-on-write: a child pays only for the pages it touches.
3. **Notify.** After a child is running, the gateway writes through agentd (no agentd change): fresh host entropy to
   `/dev/urandom`, and `generation unix_s unix_ns` to `/dev/vmgen`. The guest reseeds the kernel RNG, bumps its
   generation (`/proc/vmgen`: `generation N`, `restores M`), and steps the realtime clock to the host's time.
4. **End of branch.** `commit` kills the other children and the parent's QEMU and adopts the child (the parent's
   work directory stays, because the child's disk chain reads through it). `abort` kills the children, resumes the
   parent and re-notifies it, so its clock catches up.

`coal_snapshot` of a forkable VM does the same freeze, copies the RAM file sparsely to
`<build>/vmsnap/NAME/`, flattens the disk (`qemu-img convert`) and resumes the VM. `coal_restore` starts a new QEMU
from that directory and replaces the running VM.

## Guest interface

- `/proc/vmgen`: `generation N` (how many restores/forks this VM image has been through) and `restores M`.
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
generation. The run is deterministic apart from timing.

## Limits

- The parent stays paused while children exist (its RAM file and disk layers are the children's backing store).
  One branch at a time; `coal_fork` while a branch is open is refused.
- Only a VM booted with `forkable=true`, and it needs the virtio block device. Writes to the disk then go to an overlay;
  they do not reach `disk.img` (a whole-VM snapshot flattens its own copy).
- User-space random generators are copied with the process: a Python `random.Random` seeded before the fork gives the
  same numbers in every child. Programs must reseed after a fork, or read `/dev/urandom`.
- Network connections through the user-mode network (slirp) are not preserved: established TCP connections break in the
  children. The agentd link is re-established. Time-sensitive guest software sees a clock step at the clone.
- The shim is a workaround for QEMU 8.2 (no mapped-ram, and ignore-shared needs a shared block). It needs gcc once.
- The whole family runs under the parent's admission slot, so n children do not wait for n slots; their total
  host load is the family's.
- Snapshots are tied to the QEMU command line and the kernel they were taken with; restore under a different build
  is not supported.
- Host-side data (the RAM file on `/dev/shm`, the children's overlays) is removed on shutdown; a gateway that is killed
  can leave directories named `coal-*` in `/dev/shm`.

## Firecracker later

The guest hooks (`/dev/vmgen`, `/proc/vmgen`, RNG mixing, clock step) and the notification through agentd are
independent of QEMU. Firecracker snapshots (memory file plus VM state, restored with a private file mapping) map onto
steps 1 and 2; only `vmfork.py` would change, and the shim would not be needed.
