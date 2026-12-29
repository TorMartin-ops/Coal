"""The ext2 image builder: byte-identical output for the same tree, a clean e2fsck, the requested geometry."""
import hashlib
import os
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.dirname(HERE))

from testkit import ext2img, runner  # noqa: E402


@unittest.skipUnless(runner.DEVICES["e2fsprogs"](), "e2fsprogs not installed")
class Image(unittest.TestCase):
    def setUp(self):
        self.dir = tempfile.mkdtemp(prefix="img-test-")
        self.tree = os.path.join(self.dir, "tree")
        os.makedirs(os.path.join(self.tree, "bin"))
        with open(os.path.join(self.tree, "bin", "tool"), "wb") as f:
            f.write(b"x" * 70000)
        os.symlink("bin/tool", os.path.join(self.tree, "link"))

    def build(self, name, **kw):
        out = os.path.join(self.dir, name)
        ext2img.mkext2().build(self.tree, out, size_mib=16, **kw)
        return out

    def digest(self, path):
        with open(path, "rb") as f:
            return hashlib.sha256(f.read()).hexdigest()

    def test_same_tree_same_bytes_at_any_time(self):
        a = self.build("a.img")
        time.sleep(1.1)
        os.utime(os.path.join(self.tree, "bin", "tool"), (12345, 12345))
        self.assertEqual(self.digest(a), self.digest(self.build("b.img")))

    def test_clean_and_consistent(self):
        self.assertIsNone(ext2img.check(self.build("a.img")))

    def test_free_counts_are_recounted(self):
        """A wrong total in the superblock passes e2fsck -fn; the recount catches it, and a wrong descriptor too."""
        for bs in (1024, 4096):
            img = self.build("c%d.img" % bs, block_size=bs)
            self.assertIsNone(ext2img.counts(img))
            subprocess.run(["debugfs", "-w", "-R", "ssv free_inodes_count 7", img], capture_output=True, check=True)
            self.assertTrue(ext2img.mkext2().fsck(img)[0])
            self.assertRegex(ext2img.check(img), r"superblock says 7 free inodes, the groups have \d+")
            img = self.build("d%d.img" % bs, block_size=bs)
            subprocess.run(["debugfs", "-w", "-R", "ssv free_blocks_count 9", img], capture_output=True, check=True)
            self.assertRegex(ext2img.check(img), r"superblock says 9 free blocks")
            img = self.build("e%d.img" % bs, block_size=bs)
            subprocess.run(["debugfs", "-w", "-R", "set_bg 0 free_blocks_count 5", img], capture_output=True, check=True)
            self.assertRegex(ext2img.counts(img), r"group 0: \d+ free blocks in the bitmap, descriptor says 5")

    def test_geometry(self):
        img = self.build("a.img", block_size=1024, inode_size=128)
        out = subprocess.run(["dumpe2fs", "-h", img], capture_output=True, text=True).stdout
        self.assertRegex(out, r"Block size:\s+1024")
        self.assertRegex(out, r"Inode size:\s+128")

    def test_injected_program_is_executable(self):
        img = self.build("a.img")
        ext2img.inject(img, {"/dt/prog": b"\x7fELF....", "/dt/data": b"text"})
        out = subprocess.run(["debugfs", "-R", "stat /dt/prog", img], capture_output=True, text=True).stdout
        self.assertIn("Mode:  0755", out)
        out = subprocess.run(["debugfs", "-R", "stat /dt/data", img], capture_output=True, text=True).stdout
        self.assertIn("Mode:  0644", out)

    def test_inject_keeps_it_consistent(self):
        img = self.build("a.img")
        ext2img.inject(img, {"/etc/new/file": b"hello"})
        self.assertIsNone(ext2img.check(img))

    def names(self, img, directory="/"):
        out = subprocess.run(["debugfs", "-R", "ls -l " + directory, img], capture_output=True, text=True).stdout
        return [line.split(None, 8)[8] for line in out.splitlines() if line.strip()]

    def test_a_path_cannot_carry_a_debugfs_command(self):
        """The paths go into a script of debugfs, whose dump and rdump write host files."""
        img = self.build("a.img")
        out = os.path.join(self.dir, "written_on_the_host")
        for path in ("/b\ndump /bin/tool " + out, "/b\r\ndump /bin/tool " + out, "/b\x00", "/b\x7f", "/" + "d" * 9000 + "dump /bin/tool " + out,
                     "b", "/", "//b", "/b/", "/a/../b", "/a/./b", ""):
            before = self.names(img)
            with self.assertRaises(ValueError, msg=repr(path[:40])):
                ext2img.inject(img, {"/ahead": b"x", path: b"x"})
            self.assertFalse(os.path.exists(out), path[:40])
            self.assertEqual(self.names(img), before, "nothing of a refused set is written")

    def test_odd_but_harmless_paths_keep_their_name(self):
        img = self.build("a.img")
        ext2img.inject(img, {"/a b/c d": b"1", '/q"x': b"2", "/h #;$(x)": b"3", "/\u00e6\u00f8": b"4"})
        self.assertEqual(self.names(img, '"/a b"')[2:], ["c d"])
        self.assertTrue({"a b", 'q"x', "h #;$(x)"} <= set(self.names(img)), self.names(img))
        self.assertIsNone(ext2img.check(img))

    def test_a_tree_with_a_newline_in_a_name_is_refused(self):
        with open(os.path.join(self.tree, "x\ndump"), "w"):
            pass
        with self.assertRaises(ValueError):
            self.build("a.img")

    def test_a_tree_name_with_a_space_gets_the_fixed_times_too(self):
        with open(os.path.join(self.tree, "x y"), "w"):
            pass
        out = subprocess.run(["debugfs", "-R", 'stat "/x y"', self.build("a.img")], capture_output=True, text=True, env=dict(os.environ, TZ="UTC")).stdout
        self.assertRegex(out, r"mtime: .*Jan  1 00:00:00 2026")


if __name__ == "__main__":
    unittest.main()
