#!/usr/bin/env python3
"""Documentation checks that need no VM:

  - every relative markdown link in README.md, docs/ and the other documentation files points at a file or directory that exists;
  - every script path used in a command of a fenced block of README.md exists, and every `coaltest` suite or test it names is listed by `coaltest --list`.

Prints "ok ..." lines and exits 1 on the first group with a failure. The commands themselves are run by the kit
(`smoke/quickstart` runs the quick start; the build is every suite's first step)."""
import glob
import os
import re
import subprocess
import sys

ROOT = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
failures = []


def check(name, bad):
    if bad:
        failures.append(name)
        print("FAIL %s" % name)
        for b in bad[:20]:
            print("   " + b)
    else:
        print("ok " + name)


def doc_files():
    files = [os.path.join(ROOT, "README.md"), os.path.join(ROOT, "SECURITY.md")]
    for pat in ("docs/**/*.md", "src/CoalOS/docs/*.md", "tools/*/README.md", "tools/**/README.md"):
        files += glob.glob(os.path.join(ROOT, pat), recursive=True)
    return sorted(set(f for f in files if os.path.isfile(f)))


def links():
    bad = []
    for f in doc_files():
        text = open(f, encoding="utf-8").read()
        text = re.sub(r"```.*?```", "", text, flags=re.S)           # links inside code blocks are examples
        for m in re.finditer(r"\[[^\]]*\]\(([^)\s]+)\)", text):
            tgt = m.group(1)
            if re.match(r"^[a-z]+:", tgt) or tgt.startswith("#"):
                continue
            path = os.path.normpath(os.path.join(os.path.dirname(f), tgt.split("#")[0]))
            if not os.path.exists(path):
                bad.append("%s: %s" % (os.path.relpath(f, ROOT), tgt))
    return bad


def readme_commands():
    text = open(os.path.join(ROOT, "README.md"), encoding="utf-8").read()
    bad, kit = [], []
    for block in re.findall(r"```sh\n(.*?)```", text, flags=re.S):
        for line in block.splitlines():
            line = line.split("#")[0].strip()
            for m in re.finditer(r"(?<![\w/.-])((?:tools|scripts|src)/[\w./-]+)", line):
                if not os.path.exists(os.path.join(ROOT, m.group(1))):
                    bad.append("missing path in `%s`: %s" % (line, m.group(1)))
            m = re.search(r"coaltest\s+(.*)$", line)
            if m:
                kit += [w for w in m.group(1).split() if not w.startswith("-")]
    if kit:
        listing = subprocess.run([sys.executable, "-m", "testkit", "--list"], cwd=os.path.join(ROOT, "tools", "testkit"),
                                 capture_output=True, text=True).stdout
        for w in kit:
            if w not in listing:
                bad.append("coaltest names %r, which `coaltest --list` does not show" % w)
    return bad


def suites_documented():
    """Every suite that `coaltest --list` shows has a row in docs/testing/README.md."""
    listing = subprocess.run([sys.executable, "-m", "testkit", "--list"], cwd=os.path.join(ROOT, "tools", "testkit"),
                             capture_output=True, text=True).stdout
    doc = open(os.path.join(ROOT, "docs", "testing", "README.md"), encoding="utf-8").read()
    names = re.findall(r"^([a-z_0-9]+)\s+\d+ tests", listing, flags=re.M)
    if not names:
        return ["coaltest --list printed no suites"]
    return ["suite %s is not in docs/testing/README.md" % n for n in names if "`%s`" % n not in doc]


NOT_TOOLS = {"coal_gateway", "coal_test", "coal_vm_generation"}          # a package, a script, a libc function


def tool_names():
    """Every coal_* word in the documentation is a registered gateway tool (or one of NOT_TOOLS)."""
    sys.path.insert(0, os.path.join(ROOT, "tools", "coal-gateway"))
    from coal_gateway import tools
    known = {t.name for t in tools.TOOLS} | NOT_TOOLS
    bad = []
    for f in doc_files():
        for m in re.finditer(r"\bcoal_[a-z_]+\b", open(f, encoding="utf-8").read()):
            if m.group(0) not in known:
                bad.append("%s: %s" % (os.path.relpath(f, ROOT), m.group(0)))
    return sorted(set(bad))


def agent_ops():
    """Every op in agentd's table is in docs/agent-vm/protocol.md."""
    src = open(os.path.join(ROOT, "src", "CoalOS", "userspace", "agentd", "agentd.c"), encoding="utf-8").read()
    ops = re.findall(r'\{ "([a-z]+(?:\.[a-z_]+)?)", op_[a-z_0-9]+ \}', src)
    doc = open(os.path.join(ROOT, "docs", "agent-vm", "protocol.md"), encoding="utf-8").read()
    if len(ops) < 20:
        return ["found only %d ops in agentd.c" % len(ops)]
    return ["op %s is not in protocol.md" % o for o in ops if "`%s`" % o not in doc]


def works_rows():
    """Every status-table row marked "works" in README.md names a suite or test of the CI profile."""
    text = open(os.path.join(ROOT, "README.md"), encoding="utf-8").read()
    out = subprocess.run([sys.executable, "-m", "testkit", "--list", "--ci"], cwd=os.path.join(ROOT, "tools", "testkit"),
                         capture_output=True, text=True).stdout
    known, suite = set(), None
    for ln in out.splitlines():
        m = re.match(r"^([a-z_0-9]+)\s+\d+ tests", ln)
        if m:
            suite = m.group(1)
        elif suite and re.match(r"^\s+([a-z_0-9]+)\s", ln):
            known.add("%s/%s" % (suite, ln.split()[0]))
    bad = []
    for line in text.splitlines():
        cells = [c.strip() for c in line.strip().strip("|").split("|")]
        if line.startswith("|") and len(cells) >= 3 and cells[1].startswith("works"):
            named = re.findall(r"`([a-z0-9_]+/[a-z0-9_]+)`", cells[-1])
            if not any(n in known for n in named):
                bad.append("row %r names no CI-profile test (write it as `suite/test`)" % cells[0])
    return bad


def main():
    check("agentd ops are documented", agent_ops())
    check("documented tool names are registered tools", tool_names())
    check("every suite is documented", suites_documented())
    check("relative links in the documentation resolve", links())
    check("README commands use existing scripts and kit names", readme_commands())
    check("README rows marked works name a CI-profile test", works_rows())
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
