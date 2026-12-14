"""Host-side defences from the security audit (reports/security_audit.md) that need no QEMU."""
import os
import sys
import unittest
from unittest import mock

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import quiet                                             # noqa: E402,F401
from coal_gateway import machine                         # noqa: E402
from coal_gateway.errors import ToolError                # noqa: E402


class Network(unittest.TestCase):
    """The guest's network is restricted unless the operator opts in."""

    def nic(self, **env):
        clean = {k: v for k, v in os.environ.items() if k not in ("COAL_NIC", "COAL_NET")}
        with mock.patch.dict(os.environ, dict(clean, **env), clear=True):
            return machine.nic_arg()

    def test_restricted_by_default(self):
        self.assertIn("restrict=on", self.nic())
        self.assertIn("restrict=on", self.nic(COAL_NET=""))
        self.assertIn("restrict=on", self.nic(COAL_NET="restricted"))

    def test_open_is_an_opt_in(self):
        self.assertNotIn("restrict", self.nic(COAL_NET="open"))

    def test_unknown_mode_is_refused(self):
        with self.assertRaises(ToolError):
            self.nic(COAL_NET="everything")

    def test_explicit_nic_wins(self):
        self.assertEqual(self.nic(COAL_NIC="user,model=e1000,id=u0", COAL_NET="restricted"), "user,model=e1000,id=u0")

    def test_boot_uses_it(self):
        with open(machine.__file__) as f:
            src = f.read()
        self.assertIn('"-nic", nic_arg()', src)
        self.assertNotIn('os.environ.get("COAL_NIC", "user', src)




if __name__ == "__main__":
    quiet.main()
