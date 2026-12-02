#!/usr/bin/env python3
"""Fail a FAT copy write and verify the mount stops mutating metadata."""

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat
from fat32_write_fault_qemu import compile_probe


def boot_without_block_cache(image, work):
    staged = work / "boot-uncached.img"
    run("cp", "--reflink=auto", "--sparse=always", str(image), str(staged))
    with staged.open("rb") as disk:
        disk.seek(446)
        entry = disk.read(16)
        start, count = struct.unpack_from("<II", entry, 8)
        if entry[4] != 0x83 or not count:
            raise ValueError("expected ext2 BOOT as first MBR partition")
        disk.seek(start * 512)
        boot = disk.read(count * 512)
    partition = work / "boot-part.img"
    partition.write_bytes(boot)
    config = subprocess.check_output(
        ["debugfs", "-R", "cat /grub/grub.cfg", str(partition)],
        stderr=subprocess.DEVNULL, text=True)
    if config.count(" os.release=") != 4:
        raise ValueError("expected BIOS and EFI GRUB boot entries")
    updated = work / "grub.cfg"
    updated.write_text(config.replace(" os.release=",
                                      " block.cache=off os.release="))
    run("debugfs", "-w", "-R", "rm /grub/grub.cfg", str(partition))
    run("debugfs", "-w", "-R", f"write {updated} /grub/grub.cfg",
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
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-meta-fault-") as temp:
        work = Path(temp)
        staged = boot_without_block_cache(image, work)
        probe = compile_probe(work, "tests/fat32_metadata_fault_probe.c")
        fat = make_fat(work)
        run("mcopy", "-i", str(fat), str(probe), "::/PROBE")
        with fat.open("rb") as volume:
            boot = volume.read(512)
            reserved = struct.unpack_from("<H", boot, 14)[0]
            fat_sectors = struct.unpack_from("<I", boot, 36)[0]
            volume.seek(reserved * 512)
            first_fat = volume.read(fat_sectors * 512)
        if boot[16] != 2:
            raise ValueError("fault test needs two FAT copies")
        first_free = next(cluster for cluster in range(3, len(first_fat) // 4)
                          if struct.unpack_from("<I", first_fat,
                                                cluster * 4)[0] & 0x0fffffff == 0)
        disk = make_disk(work, fat, "disk.img")
        sector = PART_START + reserved + fat_sectors + first_free * 4 // 512
        config = work / "blkdebug.conf"
        config.write_text('[inject-error]\nevent = "write_aio"\n'
                          'iotype = "write"\nerrno = "5"\n'
                          f'sector = "{sector}"\n')
        out = work / "qemu"
        try:
            run(sys.executable, "tests/qemu_serial_dialogue.py",
                "--image", str(staged), "--extra-drive", str(disk),
                "--extra-blkdebug-config", str(config),
                "--accel", "kvm", "--cpu", "host", "--cpus", "2",
                "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
                "--step", "@prompt::mount /dev/sdb1 /mnt",
                "--step", "@prompt::cat /sys/block_cache/mode",
                "--step", "@line:0::/mnt/PROBE",
                "--step", "@line:FAT_META_WRITE_FAILED::",
                "--step", "@line:FAT_META_GATE_OK::",
                "--step", "@line:FAT_META_READ_OK::",
                "--step", "@prompt::echo FAT_META_PASS",
                "--step", "FAT_META_PASS::",
                "--reject", "FAT_CREATE_SETUP_FAIL",
                "--reject", "FAT_META_FAULT_MISSED",
                "--reject", "FAT_META_GATE_FAILED",
                "--reject", "FAT_META_READ_FAILED")
        except subprocess.CalledProcessError:
            print((out / "serial.log").read_text(errors="replace")[-3000:])
            raise
        raw = out / "extra.raw"
        part = work / "after-part.img"
        with raw.open("rb") as source, part.open("wb") as target:
            source.seek(PART_START * 512)
            left = PART_SECTORS * 512
            while left:
                chunk = source.read(min(left, 1024 * 1024))
                if not chunk:
                    raise RuntimeError("short QEMU disk")
                target.write(chunk)
                left -= len(chunk)
        run("fsck.fat", "-n", str(part))
    print("FAT32 metadata fault: PASS")


if __name__ == "__main__":
    main()
