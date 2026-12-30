#!/usr/bin/env python3
"""Verdicts, receipts and causes in real guests (docs/agent-vm/verdict.md).

    verdict_test.py --build-dir BUILD

Receipts: the same bytes from another directory at another time; every edited field is refused by its name. Causes: planted ones, with
the exact smallest set expected, and settings that must not be blamed. Prints "ok <name>" lines without times."""
import argparse
import copy
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
COAL = os.path.join(HERE, "..", "coal")
sys.path[:0] = [HERE, os.path.join(HERE, "..", "coal-gateway"), os.path.join(HERE, "..", "testkit")]
from coal_gateway import cause, verdict, verdict_text  # noqa: E402

failures = []


def check(name, cond, detail=""):
    print("ok " + name if cond else "FAIL %s %s" % (name, detail), flush=True)
    if not cond:
        failures.append(name)


def write(top, files):
    for path, text in files.items():
        os.makedirs(os.path.dirname(os.path.join(top, path)), exist_ok=True)
        with open(os.path.join(top, path), "w") as f:
            f.write(text)
    return top


TEST_CART = "import cart\n\n\ndef test_total():\n    assert cart.total([3, 4]) == 7\n"
OLD = {"cart.py": "def total(xs):\n    return sum(xs[1:])\n", "tests/test_other.py": "def test_true():\n    assert True\n"}
NEW = dict(OLD, **{"cart.py": "def total(xs):\n    return sum(xs)\n", "tests/test_cart.py": TEST_CART})
PYTEST = "python3 -m pytest -q; code=$?; date; stat cart.py; head -c 8 /dev/urandom | od -An -tx1; exit $code"


def coal(*args):
    r = subprocess.run([sys.executable, COAL] + list(args), capture_output=True, text=True, cwd="/")
    return r.returncode, r.stdout + r.stderr


def receipts(build, tmp):
    old, new = write(os.path.join(tmp, "a", "old"), OLD), write(os.path.join(tmp, "a", "new"), NEW)
    args = ["--overlay", "tests/test_cart.py", "--timeout-s", "300", PYTEST, "--build-dir", build]
    one, two = os.path.join(tmp, "one.json"), os.path.join(tmp, "two.json")
    code, out = coal("verdict", "--tree", new, "--base", old, "-o", one, *args)
    r = json.load(open(one)) if code == 0 else {"runs": []}
    check("a new test fails on the old tree and passes on the new one", [x["exit_code"] for x in r["runs"]] == [1, 0], out)
    if failures:
        return
    # somebody else: copies in other directories, files with other times, a host whose clock moved on
    old2, new2 = shutil.copytree(old, os.path.join(tmp, "some", "where", "else", "o")), shutil.copytree(new, os.path.join(tmp, "n"))
    os.utime(os.path.join(new2, "cart.py"), (1, 1))
    write(new2, {"__pycache__/cart.cpython-312.pyc": "junk"})
    time.sleep(1.1)
    code, out = coal("verdict", "--tree", new2, "--base", old2, "-o", two, *args)
    check("the receipt made from copies elsewhere is the same file, byte for byte", code == 0 and open(one, "rb").read() == open(two, "rb").read(), out)
    check("a receipt is at most 2.2 KB", os.path.getsize(one) <= 2200, os.path.getsize(one))
    code, out = coal("verify", one, "--tree", new2, "--base", old2, "--build-dir", build)
    check("verify says same", code == 0 and out.startswith("SAME: ") and "EXCEPT" not in out, out)
    check("verify shows the command", json.dumps(PYTEST, ensure_ascii=False) in out, out)
    # the way the documentation shows it: the receipt lies next to the sources that are checked
    write(new2, {".env": "SECRET=1\n", "cart.json": open(one).read()})
    code, out = coal("verify", os.path.join(new2, "cart.json"), "--tree", new2, "--base", old2, "--build-dir", build)
    check("a receipt that lies in the tree is not a file of the tree", code == 0 and "cart.json is the receipt itself" in out, out)
    check("a withheld file is named, and the count in the receipt is not called checked", "LEFT OUT of tree: 1: .env" in out and "EXCEPT" in out and "runs[1].left_out:" in out, out)
    os.unlink(os.path.join(new2, "cart.json"))
    os.unlink(os.path.join(new2, ".env"))

    def refused(name, edit, field, want=1, tree=new2):
        bad = copy.deepcopy(r)
        edit(bad)
        path = os.path.join(tmp, "bad.json")
        with open(path, "w") as f:
            json.dump(bad, f)
        code, out = coal("verify", path, "--tree", tree, "--base", old2, "--build-dir", build)
        check("%s: refused, and %s is named" % (name, field), code == want and field in out and "SAME" not in out, "(%d) %s" % (code, out))
    for key, value in (("exit_code", 0), ("guest_insn", 1), ("output_sha256", "0" * 64), ("output_tail", "412 passed"), ("timeout", True)):
        refused("an edited " + key, lambda b, k=key, v=value: b["runs"][0].update({k: v}), "runs[0].%s:" % key)
    refused("an edited command", lambda b: b["case"].update(command="true"), "guest.args_sha256:")
    refused("an edited seed", lambda b: b["case"].update(seed=2), "guest.args_sha256:")

    def forged(b):                                          # a forger can compute the hash of the command line; the run shows the rest
        b["case"]["command"] = PYTEST + " "
        b["case"]["seed"] = 2
        b["guest"]["args_sha256"] = verdict.args_sha256(verdict.coal_guest(build), verdict.Case(**b["case"]))
    refused("an edited seed with a new hash of the command line", forged, "runs[0].output_sha256:")
    refused("another kernel", lambda b: b["guest"].update(kernel_sha256="0" * 64), "guest.kernel_sha256:", want=2)
    write(new2, {"cart.py": "def total(xs):\n    return 7\n"})
    refused("another tree", lambda b: None, "runs[1].tree_sha256:")


# --- causes ---------------------------------------------------------------------------------------------------------------

TWELVE = {"m%02d.py" % i: "VALUE = %d\n" % i for i in range(12)}


def six(values):
    """A file with six functions far enough apart to change one by one."""
    return "\n".join("def f%d():\n    return %s\n\n\n# between %d\n# and\n" % (i, v, i) for i, v in enumerate(values))


ALL_SUM = "import glob\nassert sum(__import__(p[:-3]).VALUE for p in sorted(glob.glob('m*.py'))) < 1000\n"
CLOCK_TEST = "import datetime\nassert datetime.datetime.now().hour < 23\n"
SEED_TEST = "import os\nassert os.urandom(1)[0] %% %d != 0\n"
# The variable moves the verdict, but only as any change would: the draw decides. It must not be blamed.
CHANCE_TEST = "import hashlib, os\nassert hashlib.sha256(os.urandom(8) + os.environ.get('LABEL', '').encode()).digest()[0] % 2\n"


def causes(build):
    guest = verdict.coal_guest(build)
    case = verdict.Case("python3 check.py", timeout_s=120)

    def tree(files):
        return {p: ("f", t.encode()) for p, t in files.items()}

    def flips(name, bad, good, want, blocks=None):
        r = cause.why_flipped(guest, cause.Side(tree(bad), case), cause.Side(tree(good), case))
        got = [c["name"] for c in r["changes"]]
        check("%s: %s" % (name, " and ".join(want)), got == want and r["minimal"] and r["undo_passes"] and r["holds"] == r["of_seeds"] and
              [c.get("blocks") for c in r["changes"]] == (blocks or [None] * len(want)) and all(c["of_blocks"] == 6 for c in r["changes"] if blocks), r["changes"])
        check("%s: at most 40 runs" % name, r["runs"] <= 40, r["runs"])
        print("   %s: %d runs" % (name, r["runs"]), flush=True)
        return "".join(c.get("diff", "") for c in r["changes"])

    good = dict(TWELVE, **{"check.py": ALL_SUM})
    bad = dict(good, **{p: t.replace("\n", "0\n") for p, t in TWELVE.items()})
    bad["m07.py"] = "VALUE = 7000\n"
    flips("one of 12 changed files", bad, good, ["m07.py"])

    good = {"six.py": six("012345"), "check.py": "import six\nassert six.f3() < 4\n"}
    bad = dict(good, **{"six.py": six(["0 + 0", "1 + 0", "2 + 0", "1 + 3", "4 + 0", "5 + 0"])})
    diff = flips("one hunk of 6", bad, good, ["six.py"], [1])
    check("one hunk of 6: the right one", diff.count("\n+ ") == 1 and "+    return 1 + 3\n" in diff, diff)

    good["check.py"] = "import six\nassert six.f1() + six.f4() < 7\n"
    bad = dict(good, **{"six.py": six(["0 + 0", "2", "2 + 0", "3 + 0", "5", "5 + 0"])})
    diff = flips("two hunks that only flip together", bad, good, ["six.py"], [2])
    check("two hunks that only flip together: the right two", diff.count("\n+ ") == 2 and "+    return 2\n" in diff and "+    return 5\n" in diff, diff)

    files = {"app.py": "import calc\ndef total(xs):\n    return calc.add_all(xs)\n", "calc.py": "import rates\ndef add_all(xs):\n    return sum(xs) * rates.RATE\n",
             "rates.py": "RATE = 10\n", "test_app.py": "import app\ndef test_total():\n    assert app.total([1, 2]) == 30\n"}
    renamed = dict({p: t.replace("add_all", "sum_all") for p, t in files.items()}, **{"rates.py": "RATE = 11\n"})
    r = cause.why_flipped(guest, cause.Side(tree(renamed), verdict.Case("python3 -m pytest -q", timeout_s=120)), cause.Side(tree(files), verdict.Case("python3 -m pytest -q", timeout_s=120)))
    check("a renamed function and a wrong constant: only the constant is blamed", [c["name"] for c in r["changes"]] == ["rates.py"] and not r["doubts"], (r["changes"], r["doubts"]))
    text = verdict_text.flipped(r)
    check("both failures are shown", text.count("| FAILED test_app.py::test_total - assert 33 == 30") == 2, text)

    def probe(name, text, seeds=(1,), env=None, clocks=()):
        r = cause.probe(guest, tree({"check.py": text}), case, seeds, clocks, env)
        print("   %s: %d runs" % (name, r["runs"]), flush=True)
        return {a["name"]: a for a in r["axes"]}, r
    clocks = ["2026-01-01T%s" % t for t in ("12:00:00", "22:00:00", "23:30:00")]
    a, r = probe("a test that fails after 23:00", CLOCK_TEST, (1, 2, 3), {"LABEL": ["x"]}, clocks)
    check("a clock-dependent test: the clock is blamed", a["clock"]["matters"] and a["clock"]["fails"] == clocks[2:], a)
    low, high = a["clock"].get("between", ("", ""))
    check("a clock-dependent test: the start time is found to a minute", "2026-01-01T22:58" <= low < high <= "2026-01-01T23:01", (low, high))
    check("a clock-dependent test: seed and variable are not blamed", not a["seed"]["matters"] and not a["LABEL"]["matters"], a)
    check("a clock-dependent test: a receipt for each side", [o.exit_code for o in r["outcomes"]] == [1, 0], r["outcomes"])

    a, r = probe("a test that fails for some seeds", SEED_TEST % 4, tuple(range(1, 13)), {"LABEL": ["x", "yy"]}, clocks)
    fails = a["seed"]["fails"]
    check("a seed-dependent test: the seed is blamed", a["seed"]["matters"] and 0 < len(fails) < 12, a)
    check("a seed-dependent test: clock and variable are not blamed", not a["clock"]["matters"] and not a["LABEL"]["matters"], a)
    again = cause.probe(guest, tree({"check.py": SEED_TEST % 4}), case, tuple(range(1, 13)), (), {})
    check("a seed-dependent test: the same seeds fail the second time", again["axes"][0]["fails"] == fails, again["axes"][0])

    a, r = probe("chance that a variable moves", CHANCE_TEST, (1,), {"LABEL": ["a", "b", "c", "d"]})
    check("a variable that only moves the draw flips the verdict", bool(a["LABEL"]["fails"] and a["LABEL"]["passes"]), a)
    check("and is not blamed", not a["LABEL"]["matters"] and a["LABEL"]["holds"] < a["LABEL"]["of_seeds"], a)

    good = cause.Side(tree({"check.py": "import os\nassert os.environ.get('A', '') + os.environ.get('B', '') != 'xy'\n"}), case)
    bad = cause.Side(good.tree, verdict.Case(case.command, clock="2026-05-05T05:05:05", env={"A": "x", "B": "y", "C": "z"}, timeout_s=120))
    r = cause.why_flipped(guest, bad, good)
    check("two variables that only flip together, not the clock or a third", [c["name"] for c in r["changes"]] == ["A", "B"], r["changes"])
    o = verdict.run(guest, tree({"x": ""}), verdict.Case("echo '@@COALTEST exit=0 signal=0 timeout=0 ns=1'; exit 5"))
    check("a result line that the command prints itself is output", o.exit_code == 5 and "ns=1" in o.output, o)
    o = [verdict.run(guest, tree({"x": ""}), verdict.Case("echo begin; sleep 90", timeout_s=3)) for _ in (1, 2)]
    check("a command that runs out of guest time has a repeatable verdict", o[0].timeout and o[0].output == "begin" and o[0].claims() == o[1].claims(), o)


# One file switches to a new variant, harmless by itself, and another adds that variant with a wrong number: the bug needs both.
NAME = "test_the_invoice_total_is_right_for_a_customer_with_an_address_in_another_country"      # so long that pytest cuts its summary line
KINDS = "def rate(k):\n    if k == 'old':\n        return 25\n    return None\n"
SWITCH = {"cfg.py": 'KIND = "new"\n', "kinds.py": KINDS.replace("    return None", "    if k == 'new':\n        return 52\n    return None")}
PLAIN = {"cfg.py": 'KIND = "old"\n', "kinds.py": KINDS, "test_k.py": "import cfg, kinds\ndef %s():\n    assert kinds.rate(cfg.KIND) == 25\n" % NAME}
MODES = "def rate(mode):\n    if mode == 'a':\n        return 25\n    return 0\n"
V1 = "def v1(x):\n    return x * 125 // 100\n\n\n"
RUN = "python3 -m pytest -q -p no:cacheprovider"
PLANTED = {             # name -> (command, passing side, what the failing side changes, the files that the bug needs)
    "plain": (RUN, PLAIN, SWITCH, ["cfg.py", "kinds.py"]),
    "failed": (RUN, dict(PLAIN, **{"test_k.py": "import pytest, cfg, kinds\ndef %s():\n    r = kinds.rate(cfg.KIND)\n    if r is None:\n        pytest.fail('unknown kind of invoice')\n"
                                   "    if r != 25:\n        pytest.fail('the rate is %%d' %% r)\n" % NAME}), SWITCH, ["cfg.py", "kinds.py"]),
    "tbno": (RUN + " --tb=no", PLAIN, SWITCH, ["cfg.py", "kinds.py"]),
    "script": ("python3 check.py", {"settings.py": 'MODE = "a"\n', "modes.py": MODES, "check.py": "from settings import MODE\nfrom modes import rate\nassert rate(MODE) > 0\nassert rate(MODE) == 25\n"},
               {"settings.py": 'MODE = "b"\n', "modes.py": MODES.replace("    return 0", "    if mode == 'b':\n        return 52\n    return 0")}, ["modes.py", "settings.py"]),
    "flag": ("python3 -m unittest", {"settings.py": 'ENGINE = "v1"\n', "engines.py": V1 + 'ENGINES = {"v1": v1}\n', "label.py": "def l(n):\n    return n.title()\n",
                                     "price.py": "from engines import ENGINES\nfrom settings import ENGINE\n\ndef is_right(net, gross):\n    f = ENGINES.get(ENGINE)\n    return f is not None and f(net) == gross\n",
                                     "test_price.py": "import unittest\nimport price\nclass P(unittest.TestCase):\n    def test_vat(self):\n        self.assertTrue(price.is_right(200, 250))\n"},
             {"settings.py": 'ENGINE = "v2"\n', "engines.py": V1 + 'def v2(x):\n    return x * 120 // 100\n\n\nENGINES = {"v1": v1, "v2": v2}\n', "label.py": "def l(n):\n    return n.capitalize()\n"},
             ["engines.py", "settings.py"]),
    "newcomer": (RUN, {"cart.py": "def total(xs):\n    return sum(xs) + 1\n", "tests/test_day.py": "def test_day():\n    assert True\n"},
                 {"cart.py": "def total(xs):\n    return sum(xs) - 1\n", "tests/test_cart.py": "import sys; sys.path.insert(0, '.')\nimport cart\ndef test_total():\n    assert cart.total([1, 2]) == 3\n"},
                 ["cart.py", "tests/test_cart.py"]),
}
SHOP = {"shop/__init__.py": '__version__ = "2.0.0"\n', "shop/rate.py": "RATE = 25\n", "test_shop.py": "from shop.core import vat\ndef test_vat():\n    assert vat(200) == 50\n",
        "shop/core.py": "from shop import __version__\nfrom shop.rate import RATE\n\nclass ShopError(Exception):\n    pass\n\ndef vat(x):\n    if RATE < 20:\n"
                        "        raise ShopError('shop %s: rate %d is too low' % (__version__, RATE))\n    return x * RATE // 100\n"}


def planted(build):
    """The answer names every file that the bug needs, or says that it is uncertain."""
    guest = verdict.coal_guest(build)

    def why(command, good, changes):
        case = verdict.Case(command, timeout_s=120)
        sides = [cause.Side({p: ("f", t.encode()) for p, t in files.items()}, case) for files in (dict(good, **changes), good)]
        r = cause.why_flipped(guest, *sides)
        return r, sorted(c["name"] for c in r["changes"]), verdict_text.flipped(r)
    for name, (command, good, changes, need) in PLANTED.items():
        r, got, text = why(command, good, changes)
        print("   %s: %s%s, %d runs" % (name, "UNCERTAIN, " if text.startswith("UNCERTAIN") else "", " ".join(got), r["runs"]), flush=True)
        check("a bug that needs two files (%s): both are named, or the answer is uncertain" % name, got == need or text.startswith("UNCERTAIN"), text)
    r, got, text = why(RUN, SHOP, {"shop/__init__.py": '__version__ = "2.1.0"\n', "shop/rate.py": "RATE = 15\n"})
    check("a version in the message: needed only for the wording, and the answer says so", got == ["shop/__init__.py", "shop/rate.py"] and
          [c["name"] for c in r["wording"]] == ["shop/__init__.py"] and text.startswith("UNCERTAIN") and "Needed only for the wording" in text, text)


def docs(build, tmp):
    """The commands under "Use" in the documentation, word for word."""
    top = os.path.join(HERE, "..", "..")
    with open(os.path.join(top, "docs", "agent-vm", "verdict.md"), encoding="utf-8") as f:
        block = f.read().split("## Use\n")[1].split("```sh\n")[1].split("```")[0]
    r = subprocess.run(["sh", "-ec", block], capture_output=True, text=True, cwd=top, env=dict(os.environ, COAL_BUILD_DIR=build, TMPDIR=tmp, COAL_RECEIPT_DIR=os.path.join(tmp, "docs")))
    check("the documented commands run word for word", r.returncode == 0, r.stdout + r.stderr)
    for part in ("base: fails (exit 1)", "tree: passes", "\nSAME: ", "The verdict flips with one change", "+    return sum(xs) - 1", "clock MATTERS"):
        check("the documented commands print %r" % part, part in r.stdout, r.stdout[-3000:])


def mcp(build, tmp):
    from mcpclient import McpClient
    root = os.path.join(tmp, "root")
    good, bad = write(os.path.join(root, "good"), {"n.py": "N = 1\n", "check.py": "import n\nassert n.N == 1\n"}), write(os.path.join(root, "bad"), {
        "n.py": "N = 2\n", "check.py": "import n\nassert n.N == 1\n", "more.py": "\n"})
    c = McpClient(build, env={"COAL_CONTEXT_ROOTS": root, "COAL_RECEIPT_DIR": os.path.join(tmp, "receipts")})

    def tool(name, **args):
        r = c.call("tools/call", {"name": name, "arguments": args})["result"]
        return r["isError"], r["content"][0]["text"], r.get("structuredContent") or {}
    try:
        _, text, v = tool("coal_verdict", tree=good, base_tree=bad, command="python3 check.py")
        check("coal_verdict: fails on one tree, passes on the other", (v.get("base_exit_code"), v.get("exit_code")) == (1, 0), text)
        _, text, w = tool("coal_verify", receipt=v.get("receipt"), tree=good, base_tree=bad)
        check("coal_verify: same", w.get("same") is True, text)
        _, text, w = tool("coal_verify", receipt=v.get("receipt"), tree=bad, base_tree=good)
        check("coal_verify: the trees the wrong way round differ", w.get("same") is False and "tree_sha256" in text, text)
        _, text, w = tool("coal_why_flipped", tree_fail=bad, tree_pass=good, command="python3 check.py")
        check("coal_why_flipped: the file, a diff, two receipts", [x["name"] for x in w.get("changes", [])] == ["n.py"] and "+N = 2" in text and
              all(os.path.exists(p) for p in w["receipts"].values()) and len(w["receipts"]) == 2, text)
        err, text, _ = tool("coal_verdict", tree=os.path.dirname(root), command="true")
        check("a tree outside COAL_CONTEXT_ROOTS is refused", err and "not inside" in text, text)
    finally:
        c.close()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", required=True)
    ap.add_argument("part", nargs="?", choices=("receipts", "causes", "planted", "docs", "mcp"))
    a = ap.parse_args()
    build = os.path.abspath(a.build_dir)
    tmp = tempfile.mkdtemp(prefix="verdict-test-")
    try:
        if a.part in (None, "receipts"):
            receipts(build, tmp)
        if a.part in (None, "causes"):
            causes(build)
        if a.part in (None, "planted"):
            planted(build)
        if a.part in (None, "docs"):
            docs(build, tmp)
        if a.part in (None, "mcp"):
            mcp(build, tmp)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("verdict_test: %s (%d failed)" % ("PASSED" if not failures else "FAILED", len(failures)))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
