# Another VMM for sandboxes: open questions

Status 2026-12-22: **no decision.** This is not the memo with primary sources that was planned. No vendor page, documentation or
source of another VMM was read for it. What the repository and the QEMU on the build host show is marked "checked here".
Everything about Firecracker and Cloud Hypervisor is from memory and marked UNVERIFIED: check it before it decides anything.

## What a change would have to beat

Checked here, QEMU 8.2.2 without KVM, MiB. A VMM can only save its own part; the other rows stay.

| part of one sandbox at density | `pc` | `COAL_MACHINE=microvm`, small program | can another VMM save it? |
| --- | ---: | ---: | --- |
| VMM private memory before the guest runs | 15.7 | 8.4 | yes |
| VMM program and libraries, once per host | 29 | 10 | yes, matters for the first sandbox only |
| guest RAM touched at idle | 5.3 | 3.9 | only by sharing a snapshot, which QEMU does here too (0.5 per fork) |
| disk overlay | 0.5 | 0.5 | depends on the disk format |
| gateway | 9 | 3 to 4 (`COAL_GATEWAY_SHARED=1`) | no |

So the most a VMM of 0 MiB could save after the present changes is about 8 MiB per sandbox. The figure for the small program with
a guest running under KVM is not measured yet, and it decides how much there is to win.

## What Coal already has (checked here)

* The PVH entry (`boot/boot.asm`), used by `qemu -kernel` on `pc` and `microvm`.
* virtio-mmio version 2, with devices from `virtio_mmio.device=` on the command line. Interrupt lines below 16 only; a higher
  line is polled once a millisecond.
* virtio-blk, virtio-console with a port, virtio-rng, virtio-vsock; a 16550 on COM1 and COM2. No virtio-net, no virtio-balloon.
* agentd on vsock, and a gateway transport for a vsock behind a unix socket (`hvsock:PATH:PORT`).
* Clone hooks in the guest: `/dev/vmgen`, reseeding, clock step.

## Questions the memo must answer from primary sources

Firecracker:

1. What memory overhead per VM is promised, for which guest, and does it include the VMM's program pages? UNVERIFIED: 5 MiB or less
   for one vCPU and 128 MiB. Measure it with `memory_per_sandbox.py`, which already recognises the process name.
2. Which boot protocols does the current release take on x86_64, and since when PVH? UNVERIFIED: the Linux protocol always, PVH
   since about 1.12.
3. Which interrupt lines do its virtio-mmio devices get, and is there an 8259 for them, or must Coal gain an IOAPIC driver?
   UNVERIFIED: lines start at 5. This is probably the largest piece of guest work.
4. Snapshot restore: is the memory file mapped privately, and must it stay unchanged as long as a clone lives? UNVERIFIED: both yes.
   Can one snapshot be loaded many times at once with different disk and vsock paths?
5. Disk: raw files only? UNVERIFIED: yes. Then who makes a layer per sandbox and per fork: reflinks, device mapper, a layer in the
   guest? qcow2 does this today, so `coal_fork` depends on the answer.
6. What happens to an open vsock connection over snapshot and restore, and can agentd's listener go on? UNVERIFIED: connections are
   reset, listeners stay.
7. Does it support nested KVM on WSL2, where the benchmark runs, and which host kernels and CPUs for snapshots?
8. Can it be run without root, and what does its jailer need?

Cloud Hypervisor: questions 1, 4, 5 and 7, and:

9. Can memory be restored copy-on-write from a shared file, or is it read into each VM? UNVERIFIED: this changed in recent releases.
10. Its devices are on PCI with MSI-X (UNVERIFIED). Coal has neither MSI nor an IOAPIC driver: do its devices offer a line interrupt?

Both: how are releases, security fixes and packages handled? QEMU comes from the distribution with its updates.

## What would be lost (checked here, by what the gateway uses)

Record and replay and running without `/dev/kvm` (both need QEMU's TCG); the e1000 network, so `COAL_NET=open` until Coal has
virtio-net; qcow2 layers and `qemu-img`; the monitor (`coal_screen`, `coal_keys`, reset). QEMU stays for the tests either way,
so a second VMM is an addition to maintain, not a replacement.
