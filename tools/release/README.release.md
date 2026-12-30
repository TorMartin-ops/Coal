# Coal, ready to run

Coal runs a test on a source tree in a fresh virtual machine and gives a receipt that somebody else can check, and it is a sandbox that AI agents drive over MCP.
This archive holds everything that is built: nothing here needs a compiler.

**Needs** Linux on x86_64 (WSL2 works too), Python 3.9+, QEMU and e2fsprogs. On Ubuntu and Debian:

```sh
sudo apt install --no-install-recommends qemu-system-x86 qemu-utils e2fsprogs python3 git
```

**First try.** It makes a small project with a bug, writes a receipt, checks it from a clone, and finds the change that broke the test:

```sh
sh tools/coal-gateway/examples/verdict_demo.sh
```

**On your own project** (tests that run with Python 3.12, pytest or unittest, and no other packages than those in your tree):

```sh
/path/to/coal/coal verdict --tree . -o ../receipt.json 'python3 -m pytest -q'
/path/to/coal/coal verify ../receipt.json --tree .
/path/to/coal/coal why --fails . --passes .@main 'python3 -m pytest -q'
```

A receipt can be checked by anybody with **the same release**. See [docs/agent-vm/verdict.md](docs/agent-vm/verdict.md), and [docs/limits.md](docs/limits.md) for what does not work.

**For an agent** (Claude Code; other clients take the same command):

```sh
claude mcp add --transport stdio coal -- /path/to/coal/coal-mcp
```

The virtual machine has Coal's own shell and tools, but no git, compiler or package manager. Without `/dev/kvm` it is slower, and still works.

Coal is [not a hardened sandbox](docs/security/model.md). It is maintained by one person, under the MIT license; the programs that come with it
have their own licenses ([THIRD_PARTY.md](THIRD_PARTY.md)). `build/release.json` names the commit that this was built from.
Source: https://github.com/TorMartin-ops/Coal
