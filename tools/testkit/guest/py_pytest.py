"""pytest on a tiny project inside a Coal guest."""
import os
import sys

os.makedirs("/tmp/proj/tests", exist_ok=True)
with open("/tmp/proj/calc.py", "w") as f:
    f.write("def add(a, b):\n    return a + b\n\n\ndef div(a, b):\n    return a / b\n")
with open("/tmp/proj/tests/test_calc.py", "w") as f:
    f.write("""import threading

import pytest

from calc import add, div


@pytest.mark.parametrize("a,b,want", [(1, 2, 3), (-1, 1, 0), (10, 5, 15)])
def test_add(a, b, want):
    assert add(a, b) == want


def test_div_zero():
    with pytest.raises(ZeroDivisionError):
        div(1, 0)


def test_tmp_path(tmp_path):
    p = tmp_path / "x.txt"
    p.write_text("hi")
    assert p.read_text() == "hi"


def test_threads():
    out = []
    ts = [threading.Thread(target=out.append, args=(i,)) for i in range(4)]
    [t.start() for t in ts]
    [t.join() for t in ts]
    assert sorted(out) == [0, 1, 2, 3]
""")
os.chdir("/tmp/proj")
sys.path.insert(0, "/tmp/proj")
import pytest  # noqa: E402

rc = pytest.main(["-q", "-p", "no:cacheprovider", "--rootdir=/tmp/proj", "tests"])
print("py_pytest: %d passed, %d failed" % (6 if rc == 0 else 0, 0 if rc == 0 else 1), flush=True)
sys.exit(int(rc))
