"""Builds Coal OS once per coaltest invocation and fingerprints what the tests run."""
import contextlib
import os
import subprocess
from dataclasses import dataclass

from . import qemu, slots

SRC = "src/CoalOS"


class BuildError(Exception):
    pass


@dataclass
class Build:
    dir: str
    kernel: str
    disk: str                      # pristine ext2 root: every guest run works on a private copy of it
    fat_disk: str                  # pristine FAT16 root, for the FAT suite
    work_disk: str                 # the one coal-mcp and the gateway write to; reset before each host-driven test
    kernel_sha: str
    disk_sha: str
    fat_sha: str = ""

    def disk_for(self, fs):
        return self.fat_disk if fs == "fat" else self.disk

    def reset_disk(self):
        subprocess.run(["cp", "--sparse=always", self.disk, self.work_disk], check=True)


def build(repo, build_dir, log):
    """cmake + build into build_dir (incremental), holding an admission slot while the compiler runs."""
    os.makedirs(build_dir, exist_ok=True)
    jobs = str(os.cpu_count() or 2)
    steps = [["cmake", "-S", os.path.join(repo, SRC), "-B", build_dir],
             ["cmake", "--build", build_dir, "-j", jobs]]
    with contextlib.suppress(FileNotFoundError):
        os.unlink(os.path.join(build_dir, "disk.img"))     # a disk a host-driven test wrote to is never reused
    with slots.acquire("build"), open(log, "w") as out:
        for cmd in steps:
            if subprocess.run(cmd, stdout=out, stderr=subprocess.STDOUT).returncode:
                raise BuildError("%s failed; see %s" % (" ".join(cmd[:2]), log))
    kernel, disk = (os.path.join(build_dir, n) for n in ("kernel.bin", "disk.img"))
    pristine, fat = (os.path.join(build_dir, n) for n in ("disk.pristine.img", "disk-fat.pristine.img"))
    subprocess.run(["cp", "--sparse=always", disk, pristine], check=True)         # 256 MiB, nearly all holes
    subprocess.run(["cp", "--sparse=always", os.path.join(build_dir, "disk-fat.img"), fat], check=True)
    return Build(build_dir, kernel, pristine, fat, disk, qemu.sha256_file(kernel), qemu.sha256_file(pristine),
                 qemu.sha256_file(fat))
