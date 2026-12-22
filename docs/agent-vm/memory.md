# Host memory of a sandbox

`tools/bench/memory_per_sandbox.py` starts idle sandboxes and shows where their host memory is, by process and by mapping:

    python3 tools/bench/memory_per_sandbox.py --images BUILD --counts 1,5,10 --timing 10

It adds up the proportional set size (Pss) of the processes without tmpfs pages, and the guest RAM files and disk overlays on
`/dev/shm`. Kernel memory is not in it. Under TCG the translation buffer is a row of its own; under KVM it does not exist.

Measured here under TCG (2 CPUs, QEMU 8.2.2, 512 MiB guest, the distro image), MiB per sandbox without the TCG code buffer:

| configuration | 1 sandbox | 10 sandboxes, each |
| --- | ---: | ---: |
| default (`pc`) | 63.3 | 37.4 |
| `COAL_MACHINE=microvm` | 46.8 | 27.8 |
| `COAL_GATEWAY_SHARED=1` | 68.4 | 33.5 |
| both | 52.2 | 23.8 |

On `pc` the screen's memory alone is 4 MiB of huge pages, and the machine loads the libraries of devices it never uses.
