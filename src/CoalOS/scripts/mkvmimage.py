#!/usr/bin/env python3
"""Self-contained bootable images of Coal OS for real virtual machines (BIOS firmware, GRUB 2, Multiboot2).

  coal.iso       GRUB El Torito ISO: the kernel and a gzip'd ext2 root that GRUB loads as a module; the kernel serves
                 it as its RAM disk (root=ram). A live system: changes are lost at power-off. With GRUB's x86_64-efi
                 files installed, grub-mkrescue makes the ISO boot on UEFI as well.
  coal-disk.img  Raw MBR disk: GRUB's boot.img in the MBR, core.img in the gap before 1 MiB, one ext2 partition
                 (type 0x83, active) that holds the root file system with /boot/kernel.bin and /boot/grub/grub.cfg.
                 The kernel finds the partition by root=PARTUUID=<disk signature>-01 on whichever controller
                 (IDE, AHCI or virtio) the hypervisor attaches it to.

No root rights, loop devices or grub-install are needed: GRUB's images are patched in place the way grub-bios-setup
does it. Nothing comes from the host at boot (no -kernel, -initrd or -append).
"""
import argparse
import gzip
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import zlib

GRUB_PC = "/usr/lib/grub/i386-pc"
PART_START = 2048                       # sectors: 1 MiB, the usual alignment; core.img lives in the gap before it
CORE_MODULES = ["biosdisk", "part_msdos", "ext2", "normal", "configfile", "multiboot2", "gzio", "serial",
                "terminal", "echo", "test", "sleep"]           # BIOS disk access only: GRUB's own ata/ahci would hide hd0
CMDLINE = "coal.smp=all"


def grub_cfg(root, module=None, timeout=3):
    """GRUB menu: VGA and COM1 both carry the menu; the second entry starts one CPU only."""
    load = ("    module2 %s\n" % module) if module else ""
    entries = []
    for title, extra in (("Coal OS", CMDLINE), ("Coal OS (one CPU)", ""), ("Coal OS (US keyboard)", CMDLINE + " coal.keymap=us")):
        entries.append('menuentry "%s" {\n    multiboot2 /boot/kernel.bin root=%s %s\n%s    boot\n}\n'
                       % (title, root, extra, load))
    return ("serial --unit=0 --speed=115200\nterminal_input console serial\nterminal_output console serial\n"
            "set timeout=%d\nset default=0\n\n" % timeout) + "\n".join(entries)


def run(cmd, **kw):
    subprocess.run(cmd, check=True, **kw)


def build_root(args, tmp, cfg_text):
    root = os.path.join(tmp, "root.img")
    run([sys.executable, args.mkext2, "build", "--from-fat", args.fat, "--out", root, "--size-mib", str(args.root_mib)])
    cfg = os.path.join(tmp, "grub.cfg")
    with open(cfg, "w") as f:
        f.write(cfg_text)
    run([sys.executable, args.mkext2, "inject", root, "/boot/kernel.bin=" + args.kernel, "/boot/grub/grub.cfg=" + cfg])
    return root


def make_iso(args, tmp):
    stage = os.path.join(tmp, "iso")
    os.makedirs(os.path.join(stage, "boot", "grub"))
    shutil.copy(args.kernel, os.path.join(stage, "boot", "kernel.bin"))
    root = build_root(args, tmp, grub_cfg("ram"))          # the same tree; the ISO boots it from RAM
    with open(root, "rb") as src, gzip.open(os.path.join(stage, "boot", "root.img.gz"), "wb", compresslevel=9) as dst:
        shutil.copyfileobj(src, dst, 1 << 20)
    os.unlink(root)
    with open(os.path.join(stage, "boot", "grub", "grub.cfg"), "w") as f:
        f.write(grub_cfg("ram", "/boot/root.img.gz"))
    run(["grub-mkrescue", "-o", args.iso, stage], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


def make_disk(args, tmp):
    disk_id = zlib.crc32(open(args.kernel, "rb").read()) or 1   # the disk signature: stable for a given kernel
    root = build_root(args, tmp, grub_cfg("PARTUUID=%08x-01" % disk_id))
    core = os.path.join(tmp, "core.img")
    run(["grub-mkimage", "-O", "i386-pc", "-d", GRUB_PC, "-p", "(,msdos1)/boot/grub", "-o", core] + CORE_MODULES)
    core_img = bytearray(open(core, "rb").read())
    sectors = (len(core_img) + 511) // 512
    if 1 + sectors > PART_START:
        sys.exit("core.img does not fit before the partition")
    core_img += bytes(sectors * 512 - len(core_img))
    # diskboot.img (the first sector of core.img) loads the rest from the block list at its end (grub-bios-setup).
    seg = struct.unpack_from("<H", core_img, 0x1FE)[0]
    struct.pack_into("<QHH", core_img, 0x1F4, 2, sectors - 1, seg)
    if struct.unpack_from("<H", core_img, 0x1E8 + 8)[0]:
        sys.exit("diskboot.img: the block list has no terminator")

    mbr = bytearray(open(os.path.join(GRUB_PC, "boot.img"), "rb").read())
    struct.pack_into("<Q", mbr, 0x5C, 1)                    # GRUB_BOOT_MACHINE_KERNEL_SECTOR: core.img at LBA 1
    mbr[0x64] = 0xFF                                        # GRUB_BOOT_MACHINE_BOOT_DRIVE: the drive the BIOS booted
    mbr[0x66:0x68] = b"\x90\x90"                            # a hard disk: no floppy probe (grub-bios-setup does this)
    struct.pack_into("<IH", mbr, 440, disk_id, 0)
    part_sectors = os.path.getsize(root) // 512
    struct.pack_into("<B3sB3sII", mbr, 446, 0x80, b"\xfe\xff\xff", 0x83, b"\xfe\xff\xff", PART_START, part_sectors)
    mbr[462:510] = bytes(48)
    mbr[510:512] = b"\x55\xaa"

    with open(args.disk, "wb") as out:
        out.write(mbr[:512])
        out.write(core_img)
        out.seek(PART_START * 512)
        with open(root, "rb") as src:                       # keep the image sparse: skip all-zero blocks
            while True:
                blk = src.read(1 << 16)
                if not blk:
                    break
                if blk.count(0) == len(blk):
                    out.seek(len(blk), 1)
                else:
                    out.write(blk)
        out.truncate((PART_START + part_sectors) * 512)
    os.unlink(root)
    print("disk signature %08x: root=PARTUUID=%08x-01" % (disk_id, disk_id))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--kernel", required=True)
    ap.add_argument("--fat", required=True, help="the FAT image the build makes (disk-fat.img): the files of the root")
    ap.add_argument("--mkext2", required=True)
    ap.add_argument("--root-mib", type=int, default=64)
    ap.add_argument("--iso")
    ap.add_argument("--disk")
    args = ap.parse_args()
    with tempfile.TemporaryDirectory(prefix="coal-vmimg-") as tmp:
        if args.iso:
            make_iso(args, tmp)
        if args.disk:
            make_disk(args, tmp)


if __name__ == "__main__":
    main()
