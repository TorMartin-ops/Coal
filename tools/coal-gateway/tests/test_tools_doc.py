"""The tool list in docs/agent-vm/gateway.md is generated from the registry; names are unique; every tool has a description.
What coal_guide says of the kernel and of coalbox is what their sources have (tools/coal-mcp/tests/smoke_test.py runs some of it)."""
import os
import re
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import tools  # noqa: E402
from coal_gateway.guide import GUIDE  # noqa: E402

SRC = os.path.join(HERE, "..", "..", "..", "src", "CoalOS")


def source(rel):
    with open(os.path.join(SRC, rel)) as f:
        return f.read()


class ToolsDoc(unittest.TestCase):
    def test_names_are_unique(self):
        names = [t.name for t in tools.TOOLS]
        self.assertEqual(len(names), len(set(names)), sorted(n for n in set(names) if names.count(n) > 1))
        self.assertEqual(set(names), set(tools.BY_NAME))

    def test_every_tool_is_described_and_named_coal(self):
        for t in tools.TOOLS:
            self.assertTrue(t.name.startswith("coal_"), t.name)
            self.assertGreater(len(t.description), 40, t.name)

    def test_documented_table_matches_the_registry(self):
        r = subprocess.run([sys.executable, os.path.join(HERE, "..", "gen_tools_doc.py"), "--check"], capture_output=True, text=True)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)

    def test_every_group_name_is_registered_and_every_tool_is_in_a_group(self):
        import gen_tools_doc
        listed = [n for _, names in gen_tools_doc.GROUPS for n in names]
        self.assertEqual(sorted(listed), sorted(t.name for t in tools.TOOLS))


class Guide(unittest.TestCase):
    """An agent believes the guide: it once denied threads, links and loopback long after the kernel had them."""

    def between(self, start, end):
        self.assertIn(start, GUIDE)
        return GUIDE.split(start, 1)[1].split(end, 1)[0]

    def test_system_calls_are_those_of_the_table(self):
        table = {n.lower() for n in re.findall(r"^    \[SYS_(\w+)\]\s*= SC\(", source("kernel/cpu/syscall.c"), re.M)}
        self.assertGreater(len(table), 200)
        there, missing = self.between("Among them: ", ".\n").split(), self.between("Not there: ", ".\n").split()
        self.assertGreater(min(len(there), len(missing)), 9)
        self.assertEqual([n for n in there if n not in table], [], "the guide names calls that the kernel does not have")
        self.assertEqual([n for n in missing if n in table], [], "the guide denies calls that the kernel has")
        for claim, calls in (("Threads", "clone futex"), ("symbolic and hard\nlinks", "symlink link"), ("ownership", "chown")):
            self.assertIn(claim, GUIDE)
            self.assertLessEqual(set(calls.split()), table, claim)

    def test_applets_are_those_of_coalbox(self):
        have = set(re.findall(r"X\((\w+)\)", source("userspace/coalbox/applets.h"))) | {"["}
        listed = self.between("applets: [", "grep sed find xargs ls sort").split()
        self.assertEqual(sorted(listed + ["["]), sorted(have))

    def test_descriptors_and_loopback(self):
        soft, hard = re.search(r"RL_NOFILE\] = \(struct rlim\)\{ (\d+), (\d+) \}", source("kernel/process/rlimit.c")).groups()
        self.assertIn("%s descriptors per process (hard limit %s)" % (soft, hard), GUIDE)
        self.assertIn("bool net_is_loopback", source("kernel/net/net.c"))
        self.assertIn("Loopback (127.0.0.1) always works", GUIDE)

    def test_the_default_vm_has_no_card_and_no_screen(self):
        network = self.between("\nNETWORK\n", "\nTHE MACHINE\n")
        without, _ = network.split("With a card: ")              # fails when the section does not say what needs one
        for claim, where in (("no network interface", "userspace/coalbox/net.c"), ("Network is down", "userspace/libc/string.c")):
            self.assertIn(claim, without)
            self.assertIn(claim, source(where))
        for claim in ("DHCP", "10.0.2.", "COAL_NET"):
            self.assertNotIn(claim, without)
        self.assertIn("By default a QEMU microvm: no screen, no keyboard, no network card", GUIDE)
        for line in GUIDE.splitlines():
            if "coal_screen" in line and not line.startswith("coal_screen and coal_keys, and a"):      # the sentence began with coal_boot screen=true
                self.assertIn("screen=true", line)

    def test_devices_exist(self):
        have = set(re.findall(r'devfs_register_char\("(\w+)"', source("kernel/fs/devfs/devfs.c")))
        self.assertLessEqual(set(self.between("/dev           ", " and more").split(", ")), have)


if __name__ == "__main__":
    sys.path.insert(0, os.path.join(HERE, ".."))
    unittest.main()
