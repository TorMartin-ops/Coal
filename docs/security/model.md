# Threat model

**Coal is a research prototype. It is not a hardened sandbox.** It has been read for security problems twice, and some were fixed; others are
known and open (below). Do not run hostile code in it and trust the VM alone. If you need a boundary against code you do not trust, put the
whole thing in a container or a VM you already trust, and keep the host's secrets out of reach.

## What is being protected

Two things, in this order:

1. **The host** (the machine running QEMU and the gateway) from the guest, and from whatever the guest's output makes an MCP client do.
   The guest's output, file names and network traffic are untrusted input. An agent that reads them can be steered by their content (prompt
   injection), so the host-side checks do not rely on the agent behaving well.
2. **The guest kernel** from unprivileged programs in the guest. This is a weaker boundary: the in-guest agent (`agentd`) runs commands as root by
   design, and the guest is a throw-away VM.

## What Coal isolates

- **The guest is a QEMU virtual machine.** The isolation from the host is QEMU's, plus the checks in the gateway. Coal adds no host-side sandbox of its own: no seccomp, no namespaces, no separate user for QEMU. QEMU runs as the user who started the gateway.
- **The gateway keeps local access local.** The QEMU monitor and the agent link live in a directory with mode 0700. QEMU and CMake are started with argument lists, not through a shell. The HTTP endpoint listens on loopback only unless told otherwise and needs a bearer token.
- **Guest users are separated by user ids and capabilities** with the Linux permission checks for files, signals, priorities, process groups and privileged operations. Every privileged operation asks for one capability of the thread's effective set (`kernel/process/cred.c`): uid 0 has them because `set*id` and `execve` give them, and a root that drops one has lost it. Supplementary groups count in file permissions.
- **Kernel access to user memory is checked** (every range is validated against the process's mappings, SMEP and SMAP are on).

## What Coal does not isolate

- Processes in the guest are not separated by seccomp, namespaces or cgroups. None exist. Capabilities have no file capabilities or user namespaces behind them, and an operation Linux splits over several checks may ask for one capability here.
- A guest process running as root can do anything in the guest, including reading and writing the agent link and every device (device nodes are world-writable).
- The kernel is one address space with one big lock around almost all of it, written in C, about 37,700 lines, by one person. A bug in it is a guest-to-kernel escalation. A QEMU bug would be a guest-to-host escape; Coal does nothing about that.
- Side channels, resource exhaustion by the guest (a guest can use all the CPU and memory it was given), and denial of service against the gateway by a hostile guest are not defended against beyond a few caps. A hostile guest can make recordings fail to replay.
- The network stack has no firewall and has not been fuzzed or reviewed in depth against hostile peers.
- Replay bundles are not signed. A replay reports a manifest that was edited, not a recording that was made up. For a single command the exit status is what
  the guest's init reported in your own replay, by a way that the command does not have; for a session the results rest on `agentd`, which a command in the
  session can replace. What "identical" means for a bundle from somebody else: [replay.md](../agent-vm/replay.md). QEMU parses its recording, so a bundle is trusted input:
  do not replay bundles from people you do not trust (see the open items below).
- VM snapshots are trusted input too. `coal_restore` takes the program, the paths and the network from the gateway, and refuses a snapshot without exactly one
  network argument, with a vsock device that the gateway does not give, or with a disk image that names another host file. The saved device state itself is parsed by QEMU.

## Defaults

| Area | Default | How to change it |
|---|---|---|
| Guest network | **Restricted.** No network card, or on the `pc` machine QEMU user networking with `restrict=on`: the guest reaches nothing outside QEMU: no host, no LAN, no internet. | `COAL_NET=open` gives NAT to the host's loopback (10.0.2.2), its LAN and the internet. `COAL_NIC` sets the QEMU NIC argument directly. |
| Recorded sessions | No network and no disk. | Not configurable. |
| Host file transfer (`coal_read_file` with `save_to`, `coal_write_file` with `host_path`) | **Off** unless `COAL_HOST_ROOTS` is set; without it `host_path` may still read under `COAL_CONTEXT_ROOTS`, which can be mounted anyway. With roots set, only paths inside them, and never a path the secrets filter withholds. `save_to` also refuses `.git`, and an existing file unless the call says `overwrite`. | `COAL_HOST_ROOTS` is a list of directories. |
| `coal_download` | Public addresses only. | `COAL_NET=open` removes the limit. |
| Host directory mounted as context (`coal_context_mount`) | Only directories inside `COAL_CONTEXT_ROOTS`. Read-only on the host. | |
| Secrets filter | `.env`, keys, `.ssh`, `.netrc`, credential and secret files, `.git/config` and similar are withheld. It goes by known names, not by content. Matching is case-insensitive and at any depth, and a name on the never-share list stays out even if the caller asks to allow it. | `allow` re-admits ordinary patterns only. The caller of the tool chooses it, so `allow=["*"]` shares `.env` and `.git/config`. |
| Write-back from the guest (`coal_context_diff`, `coal_context_apply`) | The caller reviews a diff first; `coal_context_apply` writes exactly that diff and nothing else, refuses if the host file changed, keeps a `.coal-orig` backup. **It refuses any path inside `.git`** (hooks and repository state are never written back). Files it adds are mode 0644 unless the caller names a path as executable. Paths the secrets filter withholds are refused, and so are names with control or text direction characters and names that alias another one on Windows file systems, or `.git` or a withheld name on macOS ones. | |
| HTTP endpoint | Loopback, bearer token in a 0600 file. | See [gateway.md](../agent-vm/gateway.md). |

The MCP tool annotations tell a client which tools change state or are destructive (`coal_context_apply` is marked destructive), so that a client can ask its user first. That is a convention between the gateway and a well-behaved client, not an enforcement.

## What was audited and fixed

- **November 2026, static audit of the kernel** (25 findings). Fixed with a regression test for each where the case can be driven from a guest program: descriptor accounting on socket accept failure, signal-return state validation, the user-space base register handling, control-message parsing, deeply nested descriptor passing, trusting values from a virtio device, missing privilege checks, loopback and martian packet handling, predictable network identifiers, and several size and overflow checks. Details and outcome per finding: [audit-2026-11.md](audit-2026-11.md). One finding was invalid and says so.
- **Round 1 of a second review (read-only, then fixes).** Confirmed problems in the executable loader, in memory protection changes on shared file mappings, in the default network configuration, in context write-back, in the host file tools and in the secrets filter. The following are fixed on `main`: the loader and mapping issues, the unrestricted default network (now restricted), write-back into `.git`, the host-file tools that could overwrite or read files outside a configured root (they are now off by default and bounded by roots), the secrets-filter gaps, mapping of `O_PATH` descriptors, and an uninitialised-bytes copy in `recvmsg`.
- **Round 2 (read-only), the three most serious findings, fixed on `main`:** the shared vDSO pages can no longer be made writable by a guest process, two epoll sets that watch each other are refused instead of hanging the guest, and the in-guest agent no longer follows symbolic links that another guest user planted when it writes, removes or builds context trees.
- Regression tests for the fixes run in the kit; `guest/sec_test` is the kernel side and the `unit/gateway_*` tests are the host side ([testing](../testing/README.md)). Fixes are tested against the case that was found, not proven complete.

The reviews were done by reading code, and the first by also running reproducers. They do not show that nothing else is wrong.

## Known and not fixed

Found by the two reviews and still open, listed in general terms and not fixed on `main` at the time of writing:

- Smaller guest-internal problems: any guest user can open raw ICMP sockets and take the agent's vsock port, and console job control needs no permission. These stay inside the guest.
- Gateway and host side, lower severity: a diff to review does not point out files that something on the host runs by itself (`.vscode/tasks.json`, `.github/workflows`); a guest can make host loops and disk use unbounded; the HTTP server starts a thread per connection with no limit before authentication. **Treat bundles from others as untrusted code.**
- Network stack: incomplete protection against forged TCP resets and DHCP parsing errors that read one byte past an option.
- Arithmetic overflow in a few rarely used calls (`timerfd_settime`, `copy_file_range`) and a few suspected races that become real once the big kernel lock is split.

## Not covered yet

- Parsing of on-disk structures (ext2, FAT, the tmpfs tree) and the virtio drivers' handling of a lying device beyond what November's review covered.
- The page-fault handler, `fork`'s copy-on-write path, the scheduler and `clone` internals, in depth.
- A fuzzing campaign longer than minutes. The system call fuzzer ran fixed-seed campaigns (a 10-minute run found nothing) and is in the kit; it has not run for days.
- The network stack against hostile peers. With the default restricted network the guest's only link partner is QEMU, which limits exposure; with `COAL_NET=open`, `hostfwd` or a real LAN it does not.
- SMP races: the big kernel lock hides most of them, `debug/racecheck` covers only the code that runs without it, and SMP guests are experimental ([limits.md](../limits.md)).
- Anything that needs the code to run to confirm: the second round was reading only.
- Any assessment of QEMU, the host operating system or the MCP client.

## Reporting a problem

See [SECURITY.md](../../SECURITY.md).
