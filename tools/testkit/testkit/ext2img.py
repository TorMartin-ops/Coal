"""The ext2 image tools of the build (src/CoalOS/scripts/mkext2.py) as a module, and the e2fsck gate for guest runs."""
import importlib.util
import os

_SCRIPT = os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))),
                       "src", "CoalOS", "scripts", "mkext2.py")
_mod = None


def mkext2():
    global _mod
    if _mod is None:
        spec = importlib.util.spec_from_file_location("mkext2", _SCRIPT)
        _mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(_mod)
    return _mod


def check(image, clean=True):
    """None when e2fsck -fn finds nothing (and the volume is marked clean, if `clean`), else what is wrong."""
    m = mkext2()
    ok, text = m.fsck(image)
    if not ok:
        lines = [l for l in text.splitlines() if l and not l.startswith(("Pass ", "e2fsck "))]
        return "e2fsck -fn reports damage: " + " | ".join(lines[:6])
    state = m.state(image) if clean else "clean"
    return None if state == "clean" else "volume state after power-off is %r, not clean" % state


def inject(image, files):
    """files: guest path -> bytes. Written through debugfs, no mount and no root needed."""
    import tempfile
    with tempfile.TemporaryDirectory(prefix="inject-") as d:
        paths = {}
        for i, (guest, data) in enumerate(sorted(files.items())):
            host = os.path.join(d, str(i))
            with open(host, "wb") as f:
                f.write(data)
            if data.startswith((b"\x7fELF", b"#!")):
                os.chmod(host, 0o755)                       # programs and scripts stay executable
            paths[guest] = host
        mkext2().inject(image, paths)
