#!/usr/bin/env python3
"""Format a disposable FAT32 partition in osx64, then inspect it on Linux."""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PART_START = 2048
PART_SECTORS = 131072


def run(*args):
    subprocess.run(args, cwd=ROOT, check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-mkfs-fat32-") as temp:
        work = Path(temp)
        blank = work / "blank.img"
        with blank.open("wb") as file:
            file.truncate((PART_START + PART_SECTORS) * 512)
        with blank.open("r+b") as file:
            mbr = bytearray(512)
            mbr[450] = 0x0c
            struct.pack_into("<II", mbr, 454, PART_START, PART_SECTORS)
            mbr[510:512] = b"\x55\xaa"
            file.write(mbr)
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(blank),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mkfs.fat32 /dev/sdb",
            "--step", "specify a partition, not a whole disk::mkfs.fat32 -n OSXESP /dev/sdb1",
            "--step", "mkfs.fat32: complete::mount /dev/sdb1 /mnt",
            "--step", "@prompt::ls /mnt",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo TARGET_FAT_FORMAT_PASS",
            "--step", "TARGET_FAT_FORMAT_PASS::")
        disk = work / "formatted.img"
        run("qemu-img", "convert", "-O", "raw", str(out / "extra.qcow2"),
            str(disk))
        partition = work / "partition.img"
        with disk.open("rb") as source, partition.open("wb") as target:
            source.seek(PART_START * 512)
            remaining = PART_SECTORS * 512
            while remaining:
                data = source.read(min(1024 * 1024, remaining))
                if not data:
                    raise RuntimeError("formatted disk is truncated")
                target.write(data)
                remaining -= len(data)
        run("fsck.fat", "-n", str(partition))
        run("mdir", "-i", str(partition), "::/")
    print("Target mkfs.fat32: PASS")


if __name__ == "__main__":
    main()
