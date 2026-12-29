# Security

## Trust model

Coal OS is a hobby kernel and has had one static audit (`src/CoalOS/docs/ARCHITECTURE.md`, Security, and
`docs/security/audit-2026-11.md`). Processes have user ids with the Linux checks for signals, priorities,
process groups and privileged operations, and uid 0 may do everything. The kernel treats guest programs as
untrusted and host devices as semi-trusted, but it is not a hardened isolation boundary: there is no
capability set, no seccomp and no namespaces. Do not rely on it to contain hostile code.

It has a small IPv4 stack (e1000, TCP, UDP, ICMP, DHCP) with no firewall, no TLS and no hardening. In
the default setup QEMU's user networking puts the guest behind NAT, so nothing can reach it except
through its console, its disk image, the second serial port and ports you forward yourself
(`COAL_NIC` with `hostfwd`). The guest can reach the host (10.0.2.2) and whatever the host can reach.

## coal-mcp

`tools/coal-mcp` gives an MCP client full control of the Coal VM: it can run any command as root
inside the VM (`agentd`, the in-VM agent, runs commands as root by design; the VM is the sandbox) and
read or write any file in the VM. `coal_read_file` (`save_to`) and `coal_write_file` (`host_path`) also
read and write host files with the privileges of the user running the server, but only under the roots in
`COAL_HOST_ROOTS` (not set: `save_to` is off, `host_path` may read under `COAL_CONTEXT_ROOTS`), never a path the secrets
filter withholds, and `save_to` never inside `.git` or over an existing file unless the call says `overwrite`.
`coal_download` fetches public addresses only unless `COAL_NET=open`. The guest's network is restricted
(no host, no LAN, no internet) unless `COAL_NET=open`. Only connect MCP clients you trust.

- The QEMU monitor and COM2 sockets live in a temporary directory with mode 0700, so other local
  users cannot attach to the VM; the build directory is created with mode 0700 as well.
- QEMU and CMake are started with argument lists, never through a shell.
- `agentd` validates JSON fields, base64 input and lengths, and cuts long output (the reply says so). A command that times out is killed together with its whole process group.
- The VM disk can always be put back with `coal_snapshot` / `coal_restore` / `coal_reset`.

## Reporting a problem

Please open a GitHub issue, or for something you would rather not make public, contact the maintainer
(Tor Martin Kohle) through the address on his GitHub profile.
