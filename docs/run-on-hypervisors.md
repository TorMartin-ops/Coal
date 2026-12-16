# Running Coal OS on a hypervisor

Coal boots like an ordinary PC operating system: BIOS firmware, then GRUB, then the kernel. It needs nothing from the
host (no `-kernel`, `-initrd` or `-append`). Build the images with

    cmake -S src/CoalOS -B build && cmake --build build --target vmimage

| File | What it is |
|------|------------|
| `build/coal.iso` (9 MB) | Live CD. GRUB loads the root file system into RAM, so changes are lost at power-off. Runs with any disk controller, and with none. |
| `build/coal-disk.img` (65 MB, sparse) | Raw MBR disk: GRUB in the MBR and one ext2 root partition. The kernel finds the partition by its MBR signature (`root=PARTUUID=…-01`) on IDE, AHCI (SATA) or virtio. |

Convert the disk for each hypervisor with `qemu-img` (VirtualBox can also do it itself, see below):

    qemu-img convert -O vdi  coal-disk.img coal-disk.vdi                                    # VirtualBox
    qemu-img convert -O vpc  -o subformat=fixed,force_size coal-disk.img coal-disk.vhd      # Hyper-V
    qemu-img convert -O vmdk -o subformat=monolithicSparse coal-disk.img coal-disk.vmdk     # VMware Workstation

The GRUB menu has three entries: **Coal OS** (all CPUs), **Coal OS (one CPU)** and **Coal OS (US keyboard)**. The
default keyboard layout is Norwegian. The shell runs on the VGA console. COM1 receives the kernel log, and GRUB's menu
is mirrored there too. Use the one-CPU entry first if the default entry hangs.

## What the VM must look like

* Firmware: **BIOS (legacy)**. UEFI is not supported: the kernel's console is VGA text mode, which UEFI does not
  provide. On VMware choose BIOS, and on Hyper-V use **generation 1**.
* Disk: **IDE or SATA/AHCI** (virtio-blk under QEMU/KVM also works). SCSI controllers (LSI Logic, BusLogic,
  VMware PVSCSI, Hyper-V SCSI) and NVMe are not supported.
* Network: **Intel e1000**, any of 82540EM, 82545EM, 82543GC or 82544GC. The e1000e (82574L), PCnet, vmxnet3,
  virtio-net and Hyper-V NICs are not supported. Coal still runs without a network.
* CPUs: 1 to 16, x86-64 with NX. Memory: 512 MB or more (the ISO keeps its 64 MB root in RAM).
* A PS/2 keyboard and VGA. Every hypervisor below has both by default.

## Status

| Target | Status |
|--------|--------|
| QEMU TCG, `-machine pc` and `q35`, IDE and AHCI, e1000 and e1000-82545em, PCI bridge, Skylake-Client and EPYC CPU models, 1, 2 and 4 CPUs, ISO and disk | **tested here** (`tools/vmtest/vmboot_test.py`, 7 cases: boots, types a command into the shell, checks its output and all CPUs, gets a DHCP lease, `poweroff` or `reboot` ends the VM) |
| The VDI, VHD and VMDK conversions | **tested here** under QEMU (each one boots to init from IDE) |
| KVM (`-accel kvm`) | **tested** (2026-12-16): QEMU 8.2.2 with KVM, nested in WSL2 (kernel 6.6.87) on an Intel Core i5-13600KF, `-cpu host`. All seven cases of `tools/vmtest/vmboot_test.py` pass: IDE and AHCI disks on `pc` and `q35`, the ISO, 1 and 4 CPUs, the PCI bridge with the 82545EM card, DHCP over e1000, keyboard input, power-off and reboot. The kernel calibrated the TSC at 3493 MHz and used the TSC-deadline timer. Not tested: KVM on bare-metal Linux (not nested), and AMD hosts. |
| VirtualBox | **not tested** (not available here). Expected to work because its default devices (PIIX3, ICH8 AHCI, 82540EM, PIIX4 IDE for the CD) are ones Coal has drivers for, CPUs come from the MADT, and power-off uses its FADT (PM1 at 0x4004, S5 = 5), not QEMU's fixed port. |
| Hyper-V generation 1 | **not tested**. Expected to boot because gen 1 is a BIOS PC with IDE disks, PS/2, VGA and a MADT. **No network**: the legacy adapter is a DEC 21140 and the synthetic one needs VMBus, and Coal has neither driver. |
| VMware Workstation / Player / ESXi | **not tested**. Expected to work with a SATA disk and an e1000 NIC: both sit behind PCI-to-PCI bridges on VMware, which the PCI scan now follows (tested here with a QEMU bridge). |

---

## VirtualBox (Windows host)

Run these in `cmd.exe` or PowerShell, in the folder that holds the images (`C:\coal` below). VBoxManage lives in
`C:\Program Files\Oracle\VirtualBox`.

```bat
set PATH=%PATH%;C:\Program Files\Oracle\VirtualBox
cd C:\coal
VBoxManage createvm --name Coal --ostype Linux_64 --register
VBoxManage modifyvm Coal --firmware bios --chipset piix3 --memory 1024 --cpus 2 --ioapic on ^
    --nic1 nat --nictype1 82540EM --uart1 0x3F8 4 --uartmode1 file C:\coal\vbox-com1.log
VBoxManage storagectl Coal --name SATA --add sata --controller IntelAhci --portcount 1
VBoxManage storageattach Coal --storagectl SATA --port 0 --device 0 --type hdd --medium C:\coal\coal-disk.vdi
VBoxManage startvm Coal
```

If you have only the raw image: `VBoxManage convertfromraw coal-disk.img coal-disk.vdi --format VDI`.

To boot the ISO instead, add an IDE controller with the CD:

```bat
VBoxManage storagectl Coal --name IDE --add ide
VBoxManage storageattach Coal --storagectl IDE --port 1 --device 0 --type dvddrive --medium C:\coal\coal.iso
VBoxManage modifyvm Coal --boot1 dvd --boot2 disk
```

Stop it with `VBoxManage controlvm Coal poweroff`. Remove it with `VBoxManage unregistervm Coal --delete`. Note that
`--delete` also deletes the attached VDI, so keep a copy.

Notes: if Hyper-V, WSL2 or "Memory integrity" is on in Windows, VirtualBox runs on top of Hyper-V (a green turtle icon
in the status bar). It is slower there, and its timing differs. Say so in the report. To try one CPU, use
`--cpus 1` or the "one CPU" menu entry.

## Hyper-V generation 1 (Windows 10/11 Pro or Enterprise)

In an elevated PowerShell. The VHD must be the fixed one made above.

```powershell
New-VM -Name Coal -Generation 1 -MemoryStartupBytes 1GB -VHDPath C:\coal\coal-disk.vhd
Set-VMMemory   -VMName Coal -DynamicMemoryEnabled $false
Set-VMProcessor -VMName Coal -Count 2
Set-VMComPort  -VMName Coal -Number 1 -Path \\.\pipe\coal-com1
Start-VM -Name Coal
vmconnect.exe localhost Coal
```

To keep the COM1 log, run this in a second PowerShell window *before* `Start-VM` (it waits for the pipe):

```powershell
$p = New-Object System.IO.Pipes.NamedPipeClientStream('.', 'coal-com1', [System.IO.Pipes.PipeDirection]::In)
$p.Connect(); $r = New-Object System.IO.StreamReader($p)
while (($l = $r.ReadLine()) -ne $null) { $l | Tee-Object -FilePath C:\coal\hyperv-com1.log -Append }
```

For the ISO: `Set-VMDvdDrive -VMName Coal -Path C:\coal\coal.iso` and `Set-VMBios -VMName Coal -StartupOrder @("CD","IDE","LegacyNetworkAdapter","Floppy")`.
Stop with `Stop-VM -Name Coal -TurnOff`. Remove with `Remove-VM -Name Coal -Force`.
There is no network on Hyper-V (see above). Expect `dhcp` to be missing from the log.

## KVM (Linux host)

```sh
qemu-system-x86_64 -accel kvm -cpu host,migratable=no,+invtsc -machine q35 -m 1024 -smp 4 \
    -drive file=coal-disk.img,format=raw,if=none,id=d -device ide-hd,drive=d,bus=ide.0 \
    -nic user,model=e1000 -serial file:kvm-com1.log
```

`+invtsc` lets QEMU state the TSC rate in CPUID 0x40000010, and the kernel then uses it instead of calibrating. Without
it the kernel calibrates against the PIT, which also works. For the ISO, use `-cdrom coal.iso -boot d`. The test kit
and the coal-mcp gateway use KVM by themselves when `/dev/kvm` is usable. Set `COAL_ACCEL=tcg` for deterministic runs,
or `COAL_ACCEL=kvm` to fail if KVM is missing. Recorded runs (record/replay) always use TCG. The VM boot test runs
under KVM as `tools/vmtest/vmboot_test.py --build build`.

## VMware Workstation / Player

Put `coal-disk.vmdk` (monolithicSparse, above) and this `coal.vmx` in one folder, then open the `.vmx` ("Open a
Virtual Machine"):

```
.encoding = "UTF-8"
config.version = "8"
virtualHW.version = "19"
displayName = "Coal OS"
guestOS = "other5xlinux-64"
firmware = "bios"
memsize = "1024"
numvcpus = "2"
sata0.present = "TRUE"
sata0:0.present = "TRUE"
sata0:0.fileName = "coal-disk.vmdk"
ethernet0.present = "TRUE"
ethernet0.connectionType = "nat"
ethernet0.virtualDev = "e1000"
ethernet0.addressType = "generated"
serial0.present = "TRUE"
serial0.fileType = "file"
serial0.fileName = "coal-com1.log"
usb.present = "FALSE"
sound.present = "FALSE"
```

The important lines are `firmware = "bios"`, a **SATA** (or IDE) disk rather than SCSI, and `virtualDev = "e1000"`
rather than e1000e or vmxnet3. Lower `virtualHW.version` if your Workstation is older than 16. For the ISO add
`sata0:1.present = "TRUE"`, `sata0:1.deviceType = "cdrom-image"` and `sata0:1.fileName = "coal.iso"`.

---

## Checklist: run this and report back

For each hypervisor you try (VirtualBox, Hyper-V gen 1, VMware, KVM), with the **disk image**, and if there is time
the **ISO**:

1. The GRUB menu with three Coal OS entries appears. (yes/no)
2. The default entry ("Coal OS") reaches the `Coal OS init` banner and a shell prompt within about 10 s. If it does
   not, try "Coal OS (one CPU)" and note which one works.
3. At the prompt, type each line and note the output (the default layout is Norwegian; use the "US keyboard" entry
   if needed):
   * `uname -a`
   * `cat /proc/cpuinfo | grep -c processor`: does it match the VM's CPU count?
   * `ls /usr/bin`
   * `echo hello > /tmp/x; cat /tmp/x`
   * `date`, then `sleep 10; date`: about 10 s apart, and does it feel like 10 s on the wall clock?
   * `dmesg | grep -i -e acpi -e smp -e timer -e ahci -e ata -e e1000 -e dhcp` (on Hyper-V, no e1000/dhcp is expected)
4. `poweroff`: does the VM switch itself off? (yes, or hangs at a black screen)
5. Start it again and type `reboot`: does it come back to the GRUB menu?
6. Send back the COM1 log file (`vbox-com1.log`, `hyperv-com1.log`, `coal-com1.log` or `kvm-com1.log`), the
   hypervisor and version, the host CPU, whether Hyper-V/WSL2 was on under VirtualBox, and a photo or screenshot of
   any panic or hang.
