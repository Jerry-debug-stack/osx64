#!/usr/bin/env python3
"""Copy BOOTX64.EFI to FAT32 inside osx64, then boot that ESP with OVMF."""

import argparse
from pathlib import Path
import hashlib
import shutil
import struct
import subprocess
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk
from uefi_boot_qemu import ext2_uuid


def stage_efi_on_boot(image, work, efi):
    staged = work / "system.img"
    run("cp", "--reflink=auto", "--sparse=always", str(image), str(staged))
    with staged.open("rb") as disk:
        disk.seek(446)
        entry = disk.read(16)
        start, count = struct.unpack_from("<II", entry, 8)
        if entry[4] != 0x83 or not count:
            raise ValueError("expected ext2 BOOT as first MBR partition")
        disk.seek(start * 512)
        boot = disk.read(count * 512)
    if len(boot) != count * 512:
        raise ValueError("short BOOT partition")
    partition = work / "boot-part.img"
    partition.write_bytes(boot)
    boot_uuid = ext2_uuid(staged, start * 512)
    run("sh", "toolchain/grub/build-efi.sh", boot_uuid, str(efi))
    run("debugfs", "-w", "-R", f"write {efi} /BOOTX64.EFI",
        str(partition))
    with staged.open("r+b") as disk, partition.open("rb") as source:
        disk.seek(start * 512)
        shutil.copyfileobj(source, disk, 1024 * 1024)
    return staged


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-efi-deploy-") as temp:
        work = Path(temp)
        efi = work / "BOOTX64.EFI"
        staged = stage_efi_on_boot(image, work, efi)
        fat = work / "fat.img"
        with fat.open("wb") as file:
            file.truncate(PART_SECTORS * 512)
        run("mkfs.fat", "-F", "32", "-n", "OSXEFI", str(fat))
        disk = make_disk(work, fat, "esp-empty.img", gpt=True)
        out = work / "copy-qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(staged), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "120", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::mkdir /mnt/EFI",
            "--step", "@prompt::mkdir /mnt/EFI/BOOT",
            "--step", "@prompt::cp /boot/BOOTX64.EFI /mnt/EFI/BOOT/BOOTX64.EFI",
            "--step", "@prompt::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo EFI_DEPLOY_OK",
            "--step", "EFI_DEPLOY_OK::",
            "--reject", "Input/output error", "--reject", "No such file")
        esp = work / "esp-deployed.img"
        run("qemu-img", "convert", "-O", "raw", str(out / "extra.qcow2"),
            str(esp))
        part = work / "esp-part.img"
        with esp.open("rb") as source, part.open("wb") as target:
            source.seek(PART_START * 512)
            left = PART_SECTORS * 512
            while left:
                chunk = source.read(min(left, 1024 * 1024))
                if not chunk:
                    raise RuntimeError("short ESP disk")
                target.write(chunk)
                left -= len(chunk)
        run("fsck.fat", "-n", str(part))
        copied = work / "efi-copied.bin"
        run("mcopy", "-i", str(part), "::/EFI/BOOT/BOOTX64.EFI",
            str(copied))
        if hashlib.sha256(efi.read_bytes()).digest() != hashlib.sha256(
                copied.read_bytes()).digest():
            raise AssertionError("copied EFI file differs from source")
        run(sys.executable, "tests/uefi_boot_qemu.py", "--image", str(staged),
            "--esp-image", str(esp), "--out-dir", str(work / "ovmf-qemu"))
    print("osx64 EFI file deployment: PASS")


if __name__ == "__main__":
    main()
