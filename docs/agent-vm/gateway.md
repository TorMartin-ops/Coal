# coal-gateway

The host side of the Coal Agent VM. It starts Coal OS in QEMU (or attaches to a running one), talks to
`agentd` with the [agent protocol](protocol.md), and exposes the VM to an MCP client as tools, over
stdio or over Streamable HTTP. Python 3.9+, standard library only.

```
tools/coal-gateway/
  gateway.py                 command line: gateway.py stdio | http
  coal_gateway/
    frames.py transport.py agent.py     agent protocol: framing, carrier, multiplexed client
    machine.py                          build, QEMU, snapshots, handles (workspace_id)
    tools.py guide.py                   the tools and the system guide
    mcp.py tasks.py                     JSON-RPC dispatcher, tasks extension
    runlog.py                           per-run JSONL log
    stdio.py streamable_http.py auth.py transports and authentication
    cli.py                              options
tools/coal-mcp/server.py     the stdio entry point kept for existing setups (same tools, same options)
```

## Run it

### stdio

```sh
python3 tools/coal-gateway/gateway.py stdio                  # builds and boots on coal_boot
python3 tools/coal-mcp/server.py                             # the same thing, the original entry point
```

Options (both entry points): `--attach unix:PATH|tcp:HOST:PORT|vsock:CID:PORT|hvsock:PATH:PORT` uses an `agentd` that is
already running instead of managing QEMU; `--build-dir DIR` (default `build/coal-mcp`); `--memory MIB`
(default guest RAM, else `$COAL_MEMORY_MB`, else 512); `--log-dir DIR` (default `<build-dir>/runs`).
`COAL_PREBUILT=1` runs a build directory that was made elsewhere: `coal_boot` then never runs CMake (by default it runs the
`iso` target on every boot to pick up kernel changes), so the host needs QEMU and Python but neither CMake nor the compilers. It
boots `kernel.bin` and `disk.img` from the build directory (`kernel.iso` and `disk.img` with `--virtio ""`) and fails with a
message that names the missing file when one is not there. Recording needs `disk.pristine.img` from there as well. `coal_build`, `coal_boot rebuild=true` and `coal_reset` are refused
(`coal_reset` before it touches the disk image); snapshots, `coal_restore` and everything else work as usual. `0` or empty means off.
`--virtio blk,port,console,rng,vsock[=CID]` (or `$COAL_VIRTIO`, default `blk,port`) names the guest's virtio devices and with them the
agentd link: vsock if listed, else `port` (port 1 of a virtio-console device, `/dev/vport0p1` in the guest), else `console` (the
device's console, `/dev/hvc0`), else COM2 (see `virtio.md`). A virtio link is the default because the 16550 costs a port access or
two per byte and a virtio port one buffer per frame (numbers in `virtio.md`). `port` rather than `console` because QEMU discards a
`virtconsole`'s output while the host socket is full and holds a `virtserialport`'s until it is delivered. Beside a `port` or
`console` link the guest also has COM2 on a socket of its own: an agentd that finds no `/dev/vport0p1` (a kernel without the
driver) opens `/dev/ttyS1` instead, the gateway pings both links during `coal_boot` and stays on the one that answers. `coal_boot`
then says so, and `coal_status` names the link in use. `--virtio blk` keeps agentd on COM2 outright; `--virtio ""` boots the ISO
with the ATA disk and COM2.
A file larger than one chunk (96 KiB) is moved with up to `COAL_FS_WINDOW` chunk requests in flight (default 4, `1` waits for
every reply): the guest works on one chunk while the host encodes the next. Uploads do this only with an agentd that checks
chunk offsets (`fs_write_offset` in `hello`), so a failed chunk fails the whole upload and leaves the old file. Downloads do it
on a `port`, COM2 or vsock link the gateway set up itself, not on a `console` link or an `--attach`ed one (which may be a
`virtconsole`): replies that queue up there can be lost.
`COAL_QEMU_ARGS` adds QEMU arguments. `COAL_NET=restricted` (default: no network card, or on the `pc` machine QEMU user networking with `restrict=on`, so the guest reaches neither the host nor its LAN nor the internet) or `COAL_NET=open` (NAT to the host's loopback at 10.0.2.2, its LAN and the internet) picks the network; `COAL_NIC` replaces the network device outright.

The VM is a QEMU `microvm` unless something needs the `pc` machine: virtio devices on MMIO, two serial ports, a clock, and nothing else.
It costs the host less memory and starts faster ([memory.md](memory.md)). What decides, in this order:

1. `COAL_MACHINE=pc` or `COAL_MACHINE=microvm`, when set. (With `microvm`, the devices of the next point still get a `pc`, and `screen=true` is refused.)
2. `pc` when the configuration has something that only `pc` has, see the table.
3. `pc` when this QEMU cannot make the machine (`qemu -machine microvm,help` is asked at boot, about 10 ms).
4. `microvm`.

`coal_status` names the machine, and `coal_boot` says why when it is `pc` without `COAL_MACHINE=pc`.

| What needs `pc` | How it is asked for |
|---|---|
| screen and keyboard (`coal_screen`, `coal_keys`) | `coal_boot screen=true`; on a VM without them both tools say so |
| network card (e1000) | `COAL_NET=open` or `COAL_NIC` |
| ATA disk and CD boot | `--virtio ""`, or no `blk` in `--virtio` |
| virtio rng and vsock (PCI here) | `rng` or `vsock` in `--virtio` |
| other QEMU devices | `COAL_QEMU_ARGS` with an option that is not known to mean the same on both (`-device`, `-drive`, `-cdrom`, `-nic` ...) |

GDB works on both (`COAL_QEMU_ARGS="-s"`). Forks, VM snapshots, `COAL_CPUS` and `COAL_FREE_PAGES` work on both. A VM snapshot comes back on the
machine it was made on, whatever `COAL_MACHINE` says; a disk snapshot has no machine in it. Recorded runs and sessions always use `pc`.
On a `microvm` the guest has no network card at all, where `pc` has one that reaches nothing (`COAL_NET=restricted`): `ifconfig` fails there, and
127.0.0.1 works on both. `poweroff` in the guest halts a `microvm` without telling QEMU; on both the process stays until `coal_shutdown`.
Under KVM a `microvm` runs in `qemu-system-x86_64-microvm` when that is installed (Ubuntu's `qemu-system-x86` has it: the same QEMU, a
quarter of the size, without TCG).

`COAL_CPUS=N` (default 1, at most what the host has) gives the VM N virtual CPUs. It is off by default and new: the kernel does most
of its work under one lock, so a compile or a test run with N workers gains most of N, a search over cached files less
(`kernel/cpu/syscall_fast.c` has the system calls that do without the lock). Forks and VM snapshots keep the number of CPUs they were
made with. Recording needs one CPU: `coal_record_run` and `coal_session_start` refuse to start while `COAL_CPUS` is more than 1.

`COAL_FREE_PAGES=0` keeps the guest from giving free memory back to the host; a number of milliseconds sets how long it waits (default 5000,
[memory.md](memory.md)).

`COAL_GATEWAY_SHARED=1` makes `tools/coal-mcp/server.py` hand itself over to one server per user that has the gateway's Python
code loaded and forks a process for every client: 3 to 4 MiB each instead of 9. The client notices nothing: the same pipes, the same
exit status, a process and an environment of its own, and the VM ends when the client's process does. But QEMU is then no
descendant of the process the client started, so tools that follow the process tree (or its cgroup, for processes the client
moves later) do not find it. The server keeps its socket in `/tmp/coal-gateway-UID` (`COAL_GATEWAY_SHARED_DIR`), serves only
callers with its own user, namespaces, cgroup, capabilities and limits, and ends after 300 s without a client
(`COAL_GATEWAY_SHARED_IDLE_S`). With one sandbox it costs memory (the server itself, 5 MiB); it pays from two on.

It stays off by default. It does not depend on the machine: both are chosen in the process of the one sandbox. Before it could be the default:

- **The process tree.** Whoever starts the gateway and ends it by killing its children, process group or cgroup must still reach QEMU, and whoever
  counts memory that way must still see it. The server would have to start QEMU as a descendant of the client's process, or hand it back.
- **One sandbox.** It costs 5 MiB more there and stays 300 s after the last client. The server should start with the second client.
- **The server's life.** It belongs to the first client's cgroup: a service manager that stops that unit stops the server and every sandbox with it.
- **Separation.** All sandboxes of a user share the address layout of one Python process, so an address learned in one gateway holds in the others.
- **Reach.** Only `tools/coal-mcp/server.py` uses it, not `gateway.py stdio`.
- **Measurements.** Under KVM only its memory was measured (50 idle sandboxes, both switches: 19.1 MiB each, against 23.8 with `microvm` alone),
  not start, stop or many at once. No test starts a VM through it.

### Streamable HTTP

```sh
python3 tools/coal-gateway/gateway.py http                   # 127.0.0.1:7077, endpoint /mcp
python3 tools/coal-gateway/gateway.py http --port 8123 --token-file ~/coal.token
```

The server listens on `127.0.0.1` only. On first run it writes a random bearer token to
`~/.config/coal-gateway/token` (`$XDG_CONFIG_HOME` respected), mode 0600, in a 0700 directory. An
existing token file that is readable by group or others, or holds fewer than 16 characters, is
refused. Print it with `cat ~/.config/coal-gateway/token`; delete the file to rotate it.

| Option | Meaning |
|---|---|
| `--host`, `--port` | bind address (default `127.0.0.1`, `7077`) |
| `--token-file FILE` | where the bearer token lives |
| `--allow-origin ORIGIN` | accept browser requests from this origin as well (localhost origins always pass) |
| `--allow-non-loopback` | required to bind any non-loopback address; put TLS and OAuth 2.1 in front first |

Try it:

```sh
TOKEN=$(cat ~/.config/coal-gateway/token)
curl -s http://127.0.0.1:7077/mcp -H "Authorization: Bearer $TOKEN" -H 'Content-Type: application/json' \
  -H 'MCP-Protocol-Version: 2026-07-28' -H 'Mcp-Method: server/discover' \
  -d '{"jsonrpc":"2.0","id":1,"method":"server/discover","params":{"_meta":{"io.modelcontextprotocol/protocolVersion":"2026-07-28"}}}'
```

### Connect an MCP client

stdio, in the project's `.mcp.json` (or the equivalent command registration of your client: `python3 /path/to/repo/tools/coal-gateway/gateway.py stdio`):

```json
{
  "mcpServers": {
    "coal": {
      "command": "python3",
      "args": ["/path/to/repo/tools/coal-gateway/gateway.py", "stdio"]
    }
  }
}
```

HTTP (start the gateway first; the token reaches the client through an environment variable so it never
lands in a file you commit):

```json
{
  "mcpServers": {
    "coal": {
      "type": "http",
      "url": "http://127.0.0.1:7077/mcp",
      "headers": { "Authorization": "Bearer ${COAL_GATEWAY_TOKEN}" }
    }
  }
}
```

```sh
export COAL_GATEWAY_TOKEN=$(cat ~/.config/coal-gateway/token)
# then start your MCP client
```

## Tools

Every tool also accepts `workspace_id` and `run_id` (see Handles).

<!-- tools:begin (generated by tools/coal-gateway/gen_tools_doc.py) -->

48 tools. A tool marked destructive asks for the client's approval in clients that honour the `destructiveHint` annotation.

**VM lifecycle**

| Tool | What it does | Mode |
|---|---|---|
| `coal_guide` | Return the Coal OS system guide: file system layout, available commands, supported system calls, limits, what is safe or destructive and how to recover. | read-only |
| `coal_build` | Configure and build Coal OS with CMake. | changes state |
| `coal_boot` | Boot Coal OS in QEMU (headless) and wait until its in-OS agent agentd answers. | changes state |
| `coal_shutdown` | Power off the VM immediately (QEMU quit; unsynced writes may be lost, run `sync` first). | changes state |
| `coal_reboot` | Hard-reset the running VM (like the reset button: unsynced writes may be lost) and wait for agentd again. | changes state |
| `coal_reset` | DESTRUCTIVE: throw away the disk image, rebuild the pristine one from the sources and reboot. | destructive |
| `coal_status` | Report whether the VM is running, the workspace_id, which build directory is used, which QEMU machine it is (pc or microvm) and which link carries the agent protocol (virtio serial port, COM2 or vsock). | read-only |
| `coal_snapshot` | Save the VM under a name. | changes state |
| `coal_restore` | DESTRUCTIVE: replace the VM by a snapshot, discarding every change made since. | destructive |

**Fork (whole VM, [fork.md](fork.md))**

| Tool | What it does | Mode |
|---|---|---|
| `coal_fork` | Start n copies of the VM (1 to 64) as it is now. | changes state |
| `coal_branch_commit` | End a fork: the named child becomes the VM; the parent and the other children are discarded. | destructive |
| `coal_branch_abort` | End a fork: every child is discarded and the paused parent runs again. | destructive |

**Commands and jobs**

| Tool | What it does | Mode |
|---|---|---|
| `coal_run` | Run a shell command inside Coal OS (/bin/sh -c) and return exit code, stdout and stderr, plus structured content: exit_code, signal, duration_ms, timed_out, killed_by, cwd and per stream bytes_total, bytes_returned, truncated and the path of the full output. | changes state |
| `coal_spawn` | Start a shell command in the background and return a job handle at once. | changes state |
| `coal_jobs` | List the background jobs of this boot: handle, state, age and command. | read-only |
| `coal_job_status` | State of a background job: running or exited, exit code, signal, duration, killed_by (timeout, cancel, signal, rlimit_cpu) and any resource limit it hit. | changes state |
| `coal_job_output` | Read the output of a background job from a byte offset; pass next_offset back to read on (tail -f style). | read-only |
| `coal_job_signal` | Send a signal to a running background job's whole process group (default SIGTERM). | destructive |

**Files**

| Tool | What it does | Mode |
|---|---|---|
| `coal_read_file` | Read a file from the Coal OS file system. | destructive |
| `coal_write_file` | Write a file in the Coal OS file system. | destructive |
| `coal_download` | Download a URL on the HOST (http and https) and write it into the Coal file system. | destructive |
| `coal_ls` | List a directory in Coal OS in ls -l style (type/mode, uid, gid, size, name). | read-only |
| `coal_stat` | Type, size, mode, owner and modification time of one path in Coal OS. | read-only |
| `coal_mkdir` | Create a directory in Coal OS (parents=true also creates missing parents and accepts an existing one). | changes state |
| `coal_remove` | DESTRUCTIVE: delete a file or an empty directory in Coal OS; recursive=true deletes a whole tree. | destructive |

**Console**

| Tool | What it does | Mode |
|---|---|---|
| `coal_ps` | List processes in Coal OS (from /proc): pid, parent, state, name. | read-only |
| `coal_sysinfo` | Kernel identification (uname), uptime and memory info from Coal OS. | read-only |
| `coal_kernel_log` | Tail of the kernel's serial console log (COM1) since boot. | read-only |
| `coal_screen` | Read the 80x25 VGA text screen of the VM as plain text (what a monitor would show). | read-only |
| `coal_keys` | Type on the VM's keyboard, as a person at the console would: `text` is typed key by key (letters, digits, space, newline and common punctuation), then each name in `keys` is pressed (up, down, left, right, ret, esc, tab, backspace, ctrl-c, ctrl-d, ctrl-s, ctrl-q, ...). | changes state |

**Record and replay ([replay.md](replay.md))**

| Tool | What it does | Mode |
|---|---|---|
| `coal_record_run` | Run a shell command in a FRESH Coal OS guest under record/replay and keep a replay bundle: the command, its inputs, the recording and the result. | changes state |
| `coal_replay` | Replay a bundle made by coal_record_run (QEMU replays the recording; nothing is run for real) and compare: serial output byte for byte, exit code, guest time and what the manifest says. | read-only |
| `coal_session_start` | Start a FRESH Coal OS guest under record/replay and keep it open for several steps (coal_session_run), ending in a replayable bundle (coal_session_end). | changes state |
| `coal_session_run` | Run one shell command as the next step of the open recorded session. | changes state |
| `coal_session_write` | Write a file (text) in the open recorded session's guest. | changes state |
| `coal_session_spawn` | Start a background job in the open recorded session; its exit code is audited by the guest. | changes state |
| `coal_session_signal` | Send a signal (default 15) to a background job of the open recorded session. | changes state |
| `coal_session_wait` | Wait for a background job of the open recorded session to end and return its state. | changes state |
| `coal_session_end` | Close the recorded session and keep the bundle. | changes state |
| `coal_session_replay` | Replay a session bundle with no host (QEMU replays the recording; nothing is run for real) and compare the console byte for byte and every step of the manifest (command, order, exit code, output, guest instruction count) with it; an edited manifest differs, and the field is named. | read-only |
| `coal_session_fork` | Fork a finished recorded session: make a snapshot of its guest as it was after a given step, to start child sessions from (coal_session_start with the returned snapshot). | changes state |

**Repeatable verdicts ([verdict.md](verdict.md))**

| Tool | What it does | Mode |
|---|---|---|
| `coal_verdict` | Run a test command on a host source tree in a FRESH guest and get a verdict that can be computed again: the same tree, command, image, seed and clock gave the same output, bit for bit, in every check so far (one host, one QEMU version), with no recording and without KVM. Returns the exit code, the output and a small JSON receipt (about 2 KB) that `tools/coal verify` or coal_verify checks from the checker's own files and a build of the same sources. | changes state |
| `coal_verify` | Check a receipt of coal_verdict from your own files: the guest is built from the tree you name and the command runs again. | read-only |
| `coal_why_flipped` | Find what makes a test fail. | changes state |

**Context from the host ([context.md](context.md))**

| Tool | What it does | Mode |
|---|---|---|
| `coal_context_mount` | Mount a directory of the host (inside the gateway's allowlisted context roots, COAL_CONTEXT_ROOTS) in the guest as /ctx/<name>: the tree is there at once, with sizes and modes, and a file's data is fetched from the host when something opens it, verified in the guest against a manifest whose root hash is recorded in the session bundle. | changes state |
| `coal_context_status` | What the guest has fetched of a context mount so far (file paths, bytes) and the mount's root hash. | read-only |
| `coal_context_diff` | What the guest changed under a context mount (/ctx/<name>), as a unified diff with its sha256 and the list of added, modified and deleted files, computed against the manifest the mount was made with. | read-only |
| `coal_context_apply` | Write the reviewed changes of a context mount to the host. | destructive |

<!-- tools:end -->

`coal_run` returns text (`exit code: N`, `--- stdout ---`, `--- stderr ---`, notes) and
`structuredContent` with the envelope: `exit_code signal duration_ms timed_out killed_by cwd
rlimit_hits stdout stderr` where each stream has `text bytes_total bytes_returned truncated path`.
Arguments: `command`, `cwd`, `env`, `timeout_ms` (default 120000), `head_bytes` (2000), `tail_bytes`
(6000), `mem_mb`, `nproc`, `cpu_s`. Long output is cut to head and tail and the whole stream stays in a
file in the VM; the note names it, and `coal_read_file` with `offset`/`max_bytes` reads any part of it.
Commands are non-interactive (stdin `/dev/null`, no terminal, `PAGER=cat EDITOR=true CI=1 TERM=dumb
GIT_TERMINAL_PROMPT=0`). `env` takes 512 entries; more is an error and nothing runs.

`coal_write_file` and `coal_download` without `mode` give a file the permissions of the one it replaces, without setuid, setgid and sticky
bits. A symbolic link at the path is replaced by a file with mode 0644 and its target stays as it is. The result says when either happened.

## Handles

The server keeps no session; state lives behind explicit handles passed as ordinary arguments.

| Handle | Form | Meaning |
|---|---|---|
| `workspace_id` | `ws-1a2b3c4d` | The VM image plus its build directory. Minted on first use, stored in `<build-dir>/workspace_id`, shown by `coal_status`. Optional on every call; a wrong value is an error, so a client talking to the wrong gateway finds out |
| `run_id` | `[A-Za-z0-9][A-Za-z0-9_.-]{0,63}` | Names a sequence of calls. The client picks it; calls without one belong to this process's default run. Every call of a run is logged to the same file |
| `job_id` | `j<life>-<n>` | A background job from `coal_spawn`. `<life>` is random: a new one with every boot, copy (`coal_fork`) and restore. A copy or a restored VM also takes the handles of the jobs that it was copied with. Any other handle is refused instead of naming a different job |
| `taskId` | opaque | A task (below) |

## Long calls: the tasks extension

The server advertises `io.modelcontextprotocol/tasks` in `server/discover`. A client that declares it in
`_meta["io.modelcontextprotocol/clientCapabilities"].extensions` gets a task handle instead of a
blocking result for `coal_build`, `coal_boot`, `coal_reboot`, `coal_restore`, `coal_reset`, and for
`coal_run` when it is given an explicit `timeout_ms` above 30000:

```json
{"resultType":"task","taskId":"...","status":"working","ttlMs":3600000,"pollIntervalMs":1000, ...}
```

The client polls `tasks/get` (`Mcp-Name` header = `taskId` over HTTP). A finished task carries the tool
result in `result` (status `completed`, or `cancelled`), or `error` (`failed`). `tasks/cancel`
is cooperative: for `coal_run` it kills the command in the VM. `tasks/update` is acknowledged (no tool
asks the client for input). Tasks live in memory for one hour after they finish; they do not survive a
gateway restart. Clients without the extension, and short calls, get an ordinary result.

## HTTP details

Stateless 2026-07-28: no `initialize`, no session id, `server/discover`, per-request `_meta`. `POST
/mcp` returns one JSON response (no SSE, no server-initiated messages); notifications get 202. Older
clients that send no `MCP-Protocol-Version` header and use `initialize` are served too.

| Check | Result |
|---|---|
| `Origin` header present and not localhost or `--allow-origin` | 403 |
| Missing or wrong bearer token (compared in constant time) | 401 with `WWW-Authenticate: Bearer` |
| `GET`, `PUT`, `DELETE` on `/mcp`; any other path | 405 / 404 |
| Body over 8 MiB, no `Content-Length` | 413 / 411 |
| Body not one JSON object | 400 (`-32700` or `-32600`) |
| `Mcp-Method` / `Mcp-Name` / `MCP-Protocol-Version` disagree with the body, or `Mcp-Method` missing on a 2026-07-28 request | 400, error `-32020` |
| Unsupported `_meta` protocol version | error `-32022` |

Error replies close the connection. The access log is off (paths and arguments stay out of stderr).

### Remote use and OAuth 2.1

A static bearer token on loopback is for one user on one machine. For remote use the target is the MCP
authorization model: OAuth 2.1 with the gateway as a resource server, RFC 9728 protected-resource
metadata, Client ID Metadata Documents for registration, and TLS from a reverse proxy in front.
`auth.py` is the seam: `Authenticator` has `authenticate(headers) -> Principal | None`, `challenge()`
(the `WWW-Authenticate` value) and `resource_metadata()` (served at
`/.well-known/oauth-protected-resource` when it returns a document). An OAuth implementation validates
the access token's signature, issuer, audience and expiry and returns a `Principal` with the token's
scopes; it replaces `BearerToken` in `cli.run_http` and nothing else changes. Until then, do not use
`--allow-non-loopback` without a TLS-terminating proxy that adds its own authentication.

## Run log

Every tool call is appended to `<log-dir>/<run_id>.jsonl` (default `<build-dir>/runs`; file 0600,
directory 0700), one JSON object per line, written when the call finishes (calls that ran as a task also carry `task_id`):

```json
{"run_id":"build-fix-2","seq":3,"ts":1795000123.4,"workspace_id":"ws-1a2b3c4d","tool":"coal_run",
 "args":{"command":"make test","cwd":"/src"},"is_error":false,
 "result":{"sha256":"9f2c...","bytes":412},"started_at":1795000121.9,"duration_ms":1480,"boot":2}
```

`seq` counts from 1 per run and continues across gateway restarts. The result is recorded as a
SHA-256 and size, not copied; with the arguments it is the input of a replay (re-run the calls in order
against a restored snapshot and compare digests). Secrets stay out: `content`, `content_base64`, `data`
and `text` arguments are logged as digest and length, `env` values and any key containing `token`,
`secret`, `passw`, `authorization`, `api_key`, `credential` or `cookie` are masked, and free text is
scrubbed of `Bearer ...`, `token=`/`password=`/`secret=`/`api_key=` pairs and `user:password@` in URLs.
Strings over 1024 characters are cut. The log cannot see what a command prints, only its digest.

## Tests

```sh
python3 tools/coal-gateway/tests/test_frames.py       # codec, addresses, redaction, run log (no VM)
python3 tools/coal-gateway/tests/test_protocol.py     # protocol cases on agentd (pty) and in QEMU (TCG)
python3 tools/coal-gateway/tests/test_http.py         # HTTP, auth, tasks, run log
python3 tools/coal-gateway/tests/test_tools_doc.py    # the tool table above matches the registry (gen_tools_doc.py --write regenerates it)
python3 tools/coal-gateway/tests/test_replay_stall.py   # the replay watchdog restarts a replay whose instruction count stops moving
python3 tools/coal-mcp/tests/test_server.py           # stdio server end to end
python3 tools/coal-mcp/tests/test_agentd_fuzz.py      # hostile frames against agentd
python3 tools/coal-mcp/tests/smoke_test.py DIR        # builds in DIR, boots in QEMU, runs everything
```

`COAL_TEST_NO_QEMU=1` skips the QEMU half of `test_protocol.py`; `COAL_TEST_BUILD` sets its build
directory.
