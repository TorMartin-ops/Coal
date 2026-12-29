#!/usr/bin/env python3
"""The two QEMU machines of the gateway on real guests (TCG): what is chosen, how a screen is had, and that a VM snapshot comes back on
the machine it was made on, whatever the gateway would choose now.

    machine_test.py --build-dir BUILD         (suite fork/machine_types; it needs a host admission slot like fork_test.py)
"""
import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(HERE, "..", "coal-gateway"))
sys.path.insert(0, os.path.join(HERE, "..", "testkit"))
import fork_test  # noqa: E402
from fork_test import check, sh  # noqa: E402


def refusal(call):
    from coal_gateway.errors import ToolError
    try:
        return "no error, but %r" % (call(),)
    except ToolError as e:
        return str(e)


def on_screen(m, text, seconds=20):
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if text in m.screen():
            return True
        time.sleep(0.2)
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    os.environ["COAL_BUILD_DIR"] = ap.parse_args().build_dir
    for name in ("COAL_MACHINE", "COAL_NET", "COAL_NIC", "COAL_VIRTIO", "COAL_QEMU_ARGS"):
        os.environ.pop(name, None)
    from coal_gateway import tools
    m = fork_test.make_machine(os.environ["COAL_BUILD_DIR"], False)
    call = tools.Call(m, "machine-test")
    try:
        m.boot(forkable=True, memory_mb=128, timeout=120)
        check("the default is a microvm", m.machine_type == "microvm" and tools.coal_status(call, {})[1]["machine"] == "microvm", m.machine_type)
        check("the microvm has no screen and says how to get one", "coal_boot with screen=true" in refusal(m.screen), refusal(m.screen))
        check("a restart of the microvm", m.reboot(timeout=120) == "rebooted; agentd is ready")
        check("the clock interrupt works after it", sh(m, "sleep 1; echo woke")[1] == "woke")
        sh(m, "echo micro > /tmp/where")
        m.vm_snapshot("on-microvm")
        m.shutdown()

        tools.coal_boot(call, {"forkable": True, "memory_mb": 128, "timeout_s": 120, "screen": True})
        check("coal_boot screen=true is a pc", m.machine_type == "pc", m.machine_type)
        tools.coal_keys(call, {"text": "expr 4000 + 2\n"})
        check("what is typed is seen on the screen", on_screen(m, "4002"), m.screen())
        sh(m, "echo pc > /tmp/where")
        m.vm_snapshot("on-pc")

        for name, kind in (("on-microvm", "microvm"), ("on-pc", "pc"), ("on-microvm", "microvm")):
            said = m.vm_restore(name)
            check("%s comes back on %s" % (name, kind), m.machine_type == kind and "on the %s machine" % kind in said, said)
            check("%s has its memory" % name, sh(m, "cat /tmp/where")[1] == {"microvm": "micro", "pc": "pc"}[kind])
        os.environ["COAL_MACHINE"] = "microvm"
        m.vm_restore("on-pc")
        check("COAL_MACHINE does not change a snapshot's machine", m.machine_type == "pc" and on_screen(m, "4002"), m.machine_type)
    finally:
        m.shutdown()
    print("machine_test: %s (%d failed)" % ("FAILED" if fork_test.failures else "PASSED", len(fork_test.failures)))
    return 1 if fork_test.failures else 0


if __name__ == "__main__":
    sys.exit(main())
