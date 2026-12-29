import os
import shutil
import sys
import tempfile
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import quiet                                             # noqa: E402
from coal_gateway import context                         # noqa: E402
from coal_gateway.errors import ToolError                # noqa: E402


def put(root, rel, data=b"x", mode=None):
    p = os.path.join(root, rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data)
    if mode:
        os.chmod(p, mode)


class Base(unittest.TestCase):
    def setUp(self):
        self.t = tempfile.mkdtemp(prefix="ctx-test-")
        self.root = os.path.join(self.t, "proj")
        os.makedirs(self.root)
        self.cas = os.path.join(self.t, "cas")
        put(self.root, "main.c", b"int main(void){return 0;}\n")
        put(self.root, "inc/util.h", b"#define X 1\n")
        put(self.root, "big.bin", os.urandom(150000))
        put(self.root, "run.sh", b"#!/bin/sh\n", 0o700)

    def tearDown(self):
        shutil.rmtree(self.t, ignore_errors=True)


class ContextTest(Base):
    def test_allowlist(self):
        with self.assertRaises(ToolError):
            context.scan(self.root, roots=[])
        with self.assertRaises(ToolError):
            context.scan(self.root, roots=[os.path.join(self.t, "other")])
        os.makedirs(os.path.join(self.t, "other"))
        with self.assertRaises(ToolError):                                   # .. out of an allowed root
            context.scan(os.path.join(self.t, "other", ".."), roots=[os.path.join(self.t, "other")])
        m = context.scan(os.path.join(self.root, "inc"), roots=[self.root])  # a subdirectory of a root is fine
        self.assertEqual([e["path"] for e in m["entries"]], ["util.h"])

    def test_manifest(self):
        m = context.scan(self.root, roots=[self.root])
        e = {x["path"]: x for x in m["entries"]}
        self.assertEqual(e["inc"]["type"], "dir")
        self.assertEqual(e["big.bin"]["size"], 150000)
        self.assertEqual(len(e["big.bin"]["chunks"]), 3)
        self.assertEqual(e["run.sh"]["mode"], 0o755)
        self.assertEqual(e["main.c"]["mode"], 0o644)
        self.assertEqual(m["root_id"], context.scan(self.root, roots=[self.root])["root_id"])
        put(self.root, "main.c", b"int main(void){return 1;}\n")
        self.assertNotEqual(m["root_id"], context.scan(self.root, roots=[self.root])["root_id"])

    def test_secrets_denied_by_default(self):
        for rel in (".env", ".env.local", "deploy/server.pem", "id_rsa", ".ssh/config", "a/.aws/credentials", "x/.git-credentials",
                    ".git/config", "app/secrets.yaml", "db.kdbx"):
            put(self.root, rel, b"secret")
        put(self.root, ".git/HEAD", b"ref: refs/heads/main\n")
        put(self.root, ".env.example", b"KEY=\n")
        m = context.scan(self.root, roots=[self.root])
        paths = {e["path"] for e in m["entries"]}
        for rel in (".env", ".env.local", "deploy/server.pem", "id_rsa", ".ssh", "a/.aws", "x/.git-credentials", ".git/config", "app/secrets.yaml", "db.kdbx"):
            self.assertNotIn(rel, paths, rel)
        self.assertNotIn(".ssh/config", paths)
        self.assertIn(".git/HEAD", paths)
        put(self.root, "lib/token.py", b"x")                              # a module named token is not a secret
        self.assertIn("lib/token.py", {e["path"] for e in context.scan(self.root, roots=[self.root])["entries"]})
        self.assertIn("main.c", paths)
        self.assertGreaterEqual(m["denied"], 9)
        # allow re-admits an ordinary pattern but never key material
        m = context.scan(self.root, allow=[".env.local", "*.pem", "id_rsa"], roots=[self.root])
        paths = {e["path"] for e in m["entries"]}
        self.assertIn(".env.local", paths)
        self.assertNotIn("deploy/server.pem", paths)
        self.assertNotIn("id_rsa", paths)

    def test_filter_is_case_insensitive_nested_and_never_allow_wins(self):
        D = context.denied
        for rel in ("KEY.PEM", "deploy/Server.Key", "ID_RSA", "home/.SSH/config", "Secrets.yaml", ".ENV"):
            self.assertIsNotNone(D(rel, False), rel)
        for rel in ("sub/.git/config", "vendor/lib/.git/config", "home/.docker/config.json", "u/.config/gcloud/credentials.db"):
            self.assertIsNotNone(D(rel, False), rel)
        self.assertIsNotNone(D(".config/gcloud", True))
        self.assertIsNotNone(D("x/.config/gcloud", True))
        for rel in (".pgpass", "conf/.htpasswd", "vpn/home.ovpn", "ci/service-account-prod.json", ".vault-token"):
            self.assertIsNotNone(D(rel, False), rel)
        for rel in (".envrc", "app/.envrc", ".git/modules/lib/config", "x/.git/modules/a/modules/b/config", ".git/config.worktree",
                    ".git/worktrees/w/config.worktree", ".claude/.credentials.json", ".config/gh/hosts.yml", ".m2/settings.xml", "fn/local.settings.json",
                    ".bash_history"):
            self.assertIsNotNone(D(rel, False), rel)
        for rel in (".claude/settings.json", "settings.xml", ".git/modules/lib/HEAD", "hosts.yml"):
            self.assertIsNone(D(rel, False), rel)
        # allow re-admits ordinary patterns, whatever their case
        self.assertIsNone(D(".env.local", False, allow=[".ENV.LOCAL"]))
        self.assertIsNone(D("sub/.git/config", False, allow=["*/.git/config"]))
        # ... but never key material or cloud credentials, in any case and at any depth
        everything = ["*", "*/*", "**"]
        for rel, is_dir in (("KEY.PEM", False), ("Id_Rsa", False), ("deploy/server.Key", False), (".aws", True), (".aws/credentials", False),
                            ("home/.AWS/config", False), (".kube/config", False), (".azure", True), ("k8s/kubeconfig", False),
                            ("home/.docker/config.json", False), (".config/gcloud", True), ("x/.config/gcloud/a.json", False),
                            ("infra/terraform.tfstate", False), (".ssh", True), (".SSH/id_ed25519.pub", False)):
            self.assertIsNotNone(D(rel, is_dir, allow=everything), rel)
        for rel in (".aws/credentials", ".kube/config", "Server.PEM"):
            put(self.root, rel, b"secret")
        paths = {e["path"] for e in context.scan(self.root, allow=["*"], roots=[self.root])["entries"]}
        for rel in (".aws", ".aws/credentials", ".kube", ".kube/config", "Server.PEM"):
            self.assertNotIn(rel, paths, rel)

    def test_symlinks_never_leave_the_root(self):
        os.makedirs(os.path.join(self.t, "outside"))
        put(self.t, "outside/secret.txt", b"nope")
        os.symlink("../outside/secret.txt", os.path.join(self.root, "escape"))
        os.symlink(os.path.join(self.t, "outside"), os.path.join(self.root, "abs"))
        os.symlink("main.c", os.path.join(self.root, "alias.c"))
        os.symlink("../../outside", os.path.join(self.root, "inc", "up"))
        m = context.scan(self.root, roots=[self.root])
        paths = {e["path"]: e for e in m["entries"]}
        self.assertIn("alias.c", paths)
        self.assertEqual(paths["alias.c"]["type"], "symlink")
        for bad in ("escape", "abs", "inc/up"):
            self.assertNotIn(bad, paths)
        self.assertEqual(m["skipped"]["symlink leaving the root"], 3)
        self.assertFalse(any(e["path"].startswith("abs/") or "secret.txt" in e["path"] for e in m["entries"]))

    def test_chunks_are_verified_and_cached(self):
        m = context.scan(self.root, roots=[self.root])
        mt = context.Mount("proj", self.root, m, self.cas)
        e = next(x for x in m["entries"] if x["path"] == "big.bin")
        data = b"".join(mt.chunk(c) for c in e["chunks"])
        with open(os.path.join(self.root, "big.bin"), "rb") as f:
            self.assertEqual(data, f.read())
        self.assertTrue(os.path.exists(os.path.join(self.cas, e["chunks"][0][:2], e["chunks"][0])))
        os.unlink(os.path.join(self.root, "big.bin"))                       # now served from the CAS
        self.assertEqual(mt.chunk(e["chunks"][1]), data[context.CHUNK:2 * context.CHUNK])
        with self.assertRaises(ToolError):
            mt.chunk("0" * 64)                                              # not in the manifest

    def test_changed_file_is_refused(self):
        m = context.scan(self.root, roots=[self.root])
        mt = context.Mount("proj", self.root, m, self.cas)
        put(self.root, "main.c", b"changed after the scan\n")
        sha = next(x for x in m["entries"] if x["path"] == "main.c")["chunks"][0]
        with self.assertRaises(ToolError) as c:
            mt.chunk(sha)
        self.assertIn("changed", str(c.exception))

    def test_swapped_for_symlink_is_refused(self):
        m = context.scan(self.root, roots=[self.root])
        mt = context.Mount("proj", self.root, m, self.cas)
        put(self.t, "outside.txt", b"int main(void){return 0;}\n")
        os.unlink(os.path.join(self.root, "main.c"))
        os.symlink(os.path.join(self.t, "outside.txt"), os.path.join(self.root, "main.c"))
        sha = next(x for x in m["entries"] if x["path"] == "main.c")["chunks"][0]
        with self.assertRaises(ToolError):                                  # O_NOFOLLOW: the same bytes behind a link are still refused
            mt.chunk(sha)


class FakeGuest:
    """Stands in for AgentClient: keeps the manifest bytes it was sent and hashes them as agentd does."""
    def __init__(self):
        self.listeners, self.reqs, self.text, self.got = [], [], b"", {}

    def add_listener(self, fn):
        self.listeners.append(fn)

    def request(self, op, timeout=0, **f):
        import base64
        import hashlib
        self.reqs.append((op, f))
        if op == "ctx.begin":
            self.text = context.HEADER
            return {}
        if op == "ctx.add":
            d = base64.b64decode(f["data"])
            assert d.endswith(b"\n")
            self.text += d
            return {}
        if op == "ctx.end":
            return {"root_id": hashlib.sha256(self.text).hexdigest(), "root": "/ctx/" + f["cmd"]}
        if op == "ctx.data":
            d = base64.b64decode(f["data"])
            self.got[hashlib.sha256(d).hexdigest()] = d
            return {}
        if op == "ctx.refuse":
            self.refused = f
            return {}
        raise AssertionError(op)


class MountsTest(Base):
    def test_mount_and_serve(self):
        import time
        g = FakeGuest()
        cm = context.ContextMounts(g, roots=[self.root], cas=self.cas)
        r = cm.mount(self.root, "proj")
        self.assertEqual(r["root_id"], g and context.root_id(context.scan(self.root, roots=[self.root])["entries"]))
        self.assertIn(b"\tmain.c\t\t", g.text)
        self.assertIn(b"f\t644\t26\t", g.text)
        big = next(e for e in cm.mounts["proj"].manifest["entries"] if e["path"] == "big.bin")
        for sha in big["chunks"][:2]:
            for fn in g.listeners:
                fn({"event": "ctx.need", "mount": "proj", "sha": sha, "size": 1})
        for _ in range(100):
            if len(g.got) == 2:
                break
            time.sleep(0.02)
        self.assertEqual(set(g.got), set(big["chunks"][:2]))
        for fn in g.listeners:                                      # an unknown chunk is not served and leaves a reason
            fn({"event": "ctx.need", "mount": "proj", "sha": "1" * 64})
        for _ in range(100):
            if cm.errors:
                break
            time.sleep(0.02)
        self.assertEqual(len(g.got), 2)
        self.assertIn("not in the manifest", cm.errors[0])
        put(self.root, "main.c", b"changed after the mount\n")       # the host refuses what changed since the scan, at once
        msha = next(e for e in cm.mounts["proj"].manifest["entries"] if e["path"] == "main.c")["chunks"][0]
        g.refused = None
        for fn in g.listeners:
            fn({"event": "ctx.need", "mount": "proj", "sha": msha})
        for _ in range(100):
            if getattr(g, "refused", None):
                break
            time.sleep(0.02)
        self.assertEqual((g.refused["path"], g.refused["stream"], g.refused["mode"]), (msha, "changed", 116))
        cm.close()
        with self.assertRaises(ToolError):
            context.ContextMounts(g, roots=[self.t + "/nowhere"], cas=self.cas).mount(self.root, "x")


if __name__ == "__main__":
    quiet.main()
