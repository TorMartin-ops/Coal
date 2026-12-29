# Host memory of a sandbox

`tools/bench/memory_per_sandbox.py` starts idle sandboxes and shows where their host memory is, by process and by mapping:

    python3 tools/bench/memory_per_sandbox.py --images BUILD --counts 1,5,10 --timing 10

It adds up the proportional set size (Pss) of the processes without tmpfs pages, and the guest RAM files and disk overlays on
`/dev/shm`. Kernel memory is not in it. Under TCG the translation buffer is a row of its own; under KVM it does not exist.

Measured here under TCG (2 CPUs, QEMU 8.2.2, 512 MiB guest, the distro image), MiB per sandbox without the TCG code buffer:

| configuration | 1 sandbox | 10 sandboxes, each |
| --- | ---: | ---: |
| `microvm` (the default) | 46.8 | 27.8 |
| `COAL_MACHINE=pc` | 63.3 | 37.4 |
| `COAL_MACHINE=pc COAL_GATEWAY_SHARED=1` | 68.4 | 33.5 |
| `COAL_GATEWAY_SHARED=1` | 52.2 | 23.8 |

Under KVM (29 December 2026, i5-13600KF, nested in WSL2, one run of agentbench on each machine):

| | `microvm` | `pc` |
| --- | ---: | ---: |
| start until the first command has answered, median of 10 | 121 ms | 178 ms |
| ten at once, median of 10 | 140 ms | 263 ms |
| one idle sandbox | 33 MiB | 61 MiB |
| 50 idle sandboxes together | 1,192 MiB | 1,769 MiB |

That is why the gateway chooses `microvm` when nothing needs `pc`; [gateway.md](gateway.md) has the rules and what `pc` has that `microvm`
lacks. No row for files or commands was clearly slower.

On `pc` the screen's memory alone is 4 MiB of huge pages, and the machine loads the libraries of devices it never uses.

Two things need no switch. Under KVM the QEMU of a forkable VM gets no transparent huge pages: its guest RAM is a tmpfs file, so they only
round QEMU's own heap up, to three times its size where the host has them always on. And `qemu-system-x86_64-microvm`, which
unlike the full program does not trim its heap when idle, is made to do it once, two seconds after its start (the
`LD_PRELOAD` shim in `vmfork.py`): 11.4 -> 8.4 MiB of private memory before the guest runs. The full program holds 13.4 MiB
with the same machine and 15.7 MiB with `pc`, and maps 22 to 29 MiB of program and library files where the small one maps 10.

A sandbox gives memory back when it has not needed it for a while. The guest tells QEMU which pages are free (virtio-balloon, only its
free page reporting) and QEMU drops them: 5 s after 16 MiB have become free, smaller amounts within about half a minute, so that a command
every few seconds does not pay for new pages each time. After a 100 MB file in `/tmp` the guest RAM is 106 MiB; 5 s after the file is
deleted it is 6 MiB again, where it used to stay at 106. A cached file of the disk is not free memory and stays. `COAL_FREE_PAGES=0`
leaves the device out, `COAL_FREE_PAGES=MS` changes the 5 s. A recorded session does not have the device. The time per command, to start and
at idle did not change measurably under TCG; it has not been measured under KVM.

A copy maps the RAM file that the others read, and QEMU would punch the hole into that file. The `LD_PRELOAD` shim keeps it from doing so:
a copy drops only its own pages (`fork/free_pages`; without the shim's part, the other copies lose their files).

Memory that nobody had written when the copy was made is a hole in that file. The shim maps holes of 256 KiB and more as plain empty memory.
Mapped from the file, each page the copy writes there would exist twice, in the file and in the copy: a 100 MB file in a copy cost 192 MiB of
host memory, now 97, and all of it is back 5 s after the file is deleted, where half used to take 15 to 40 s.

Copies made with `coal_fork` share the guest RAM they do not write: 0.5 MiB of it is private per copy instead of 3.9, and ten
copies of a `microvm` cost 18.4 MiB each with `COAL_GATEWAY_SHARED=1` (template included) against 23.8 for ten that booted. Starting every sandbox
that way is not implemented: the copies would also share the address layout of everything that ran before the copy was made.

Other virtual machine monitors: [other-vmm.md](other-vmm.md) (Coal stays on QEMU for now, and why).
