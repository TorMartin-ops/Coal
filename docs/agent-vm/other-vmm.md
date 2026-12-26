# Another VMM for sandboxes: not now

Status 2026-12-26: **Coal stays on QEMU.** Firecracker could save about 3 MiB per sandbox and would cost disk layers, a second machine to
maintain and new restore code. Giving back memory that a sandbox has used saves far more, and helps on any VMM.

Read for this: the sources and documentation of Firecracker (`4c43556`, 2026-12-23, after v1.19.0) and Cloud Hypervisor (`f6dd099`,
2026-12-25, after v55.0). Nothing was run on either: the build host has no `/dev/kvm`. Rows about Coal and QEMU were measured here.

## What there is to win

QEMU 8.2.2 without KVM, MiB per sandbox at density:

| part of one sandbox | `pc` | `COAL_MACHINE=microvm`, small program | Firecracker |
| --- | ---: | ---: | --- |
| VMM private memory | 15.7 | 8.4 | at most 5 promised, for 1 CPU and 128 MiB of guest RAM |
| VMM program and libraries, once per host | 29 | 10 | the program file of v1.19.0 is 3.8 |
| guest RAM touched at idle | 5.3 | 3.9 | the same |
| disk overlay | 0.5 | 0.5 | needs a replacement, see below |
| gateway | 9 | 3 to 4 (`COAL_GATEWAY_SHARED=1`) | the same |

So 8.4 becomes 5 or less: about 3.4 MiB of the 23.8 that each of ten sandboxes takes with both switches on. The promise is Firecracker's
own (`SPECIFICATION.md`), can be exceeded with many vsock connections, and was not checked with a 512 MiB guest.

For comparison, a sandbox that handled a 100 MB file keeps 122 MiB until it ends ([memory.md](memory.md)).

## Firecracker, question by question

| question | answer | source |
| --- | --- | --- |
| Will it boot Coal's kernel? | Probably. It uses PVH when the ELF note is there (since v1.12.0), and Coal has the note. | `docs/pvh.md`, `CHANGELOG.md` |
| Interrupts | virtio-mmio devices get lines from 5 to 23. KVM's in-kernel chip has both the 8259 and the IOAPIC. Coal takes lines below 16, enough for 11 devices, so an IOAPIC driver is probably not needed first. | `arch/x86_64/layout.rs`, `vm.rs` |
| Snapshot | The memory file is mapped privately and copied on write. It must be kept as long as a clone lives. Many clones can share it, as `coal_fork` does with QEMU, without our `LD_PRELOAD` shim. | `docs/snapshotting/snapshot-support.md` |
| Different disk and vsock per clone | Yes, `drive_overrides` and `vsock_override` when the snapshot is loaded. The new disk must have the same contents as the old one. | same |
| vsock over a restore | Open connections are closed, listening sockets go on. agentd would have to accept a new connection. | same |
| Disks | `Raw`, or `Vmdk` read-only. No qcow2 and no writable layer, so each sandbox and each fork needs a reflink copy, device mapper or an overlay in the guest. | `firecracker.yaml` |
| Nested KVM | Described for development machines. WSL2 is not mentioned. | `docs/dev-machine-setup.md` |
| Support | Patches for the last two minor releases, at least six months for each. | `docs/RELEASE_POLICY.md` |

## Cloud Hypervisor

* It can restore memory copy-on-write from a shared file (`memory_restore_mode=copyonwrite`; the file must stay unchanged), and snapshot
  only what changed. Copying everything is still the default (`docs/snapshot_restore.md`).
* It has qcow2 with backing files, off unless `backing_files=on` (`docs/threat-model.md`). That fits `coal_fork` better than Firecracker.
* Its virtio devices are on PCI and signal with MSI-X; no line interrupt was found in its virtio-pci code. Coal has no MSI, so it would have
  to poll or gain an MSI-X driver first.
* No figure for memory per VM was found in its documentation.
* A new major release about every six weeks, with fixes for about twelve (`docs/releases.md`).

## What would be lost

Record and replay and running without `/dev/kvm` (both need QEMU's TCG); the e1000 network, so `COAL_NET=open` until Coal has
virtio-net; `qemu-img`; the monitor (`coal_screen`, `coal_keys`, reset). QEMU stays for the tests either way,
so a second VMM is an addition to maintain, not a replacement.

## What would change the answer

* The small QEMU program turns out to hold much more than 8.4 MiB with a guest running under KVM. That is not measured yet.
* Someone needs Firecracker's jailer, or has a host where only Firecracker is allowed.
* Coal gets an overlay in the guest or uses reflinks for other reasons. Then the largest obstacle is gone.

## Before that: give memory back

The guest cannot return pages it no longer uses: there is no balloon driver. QEMU as we start a forkable VM would punch the hole into the RAM
file that the copies still read ([memory.md](memory.md)), so reporting free pages has to be limited to VMs that have not been forked, or forks
have to map the file differently. This is the next piece of work on host memory.
