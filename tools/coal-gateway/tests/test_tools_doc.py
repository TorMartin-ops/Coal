"""The tool list in docs/agent-vm/gateway.md is generated from the registry; names are unique; every tool has a description."""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, ".."))
from coal_gateway import tools  # noqa: E402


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


if __name__ == "__main__":
    sys.path.insert(0, os.path.join(HERE, ".."))
    unittest.main()
