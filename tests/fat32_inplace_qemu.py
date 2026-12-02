#!/usr/bin/env python3
"""Overwrite an existing FAT32 file on osx64 and check it from Linux."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from fat32_read_qemu import make_disk, make_fat


ROOT = Path(__file__).resolve().parents[1]
PART_START = 2048
PART_SECTORS = 131072


def run(*args):
    subprocess.run(args, check=True, cwd=ROOT)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-write-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "60", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::printf XYZ | dd of=/mnt/HELLO.TXT bs=1 conv=notrunc",
            "--step", "@prompt::cat /mnt/HELLO.TXT",
            "--step", "XYZ32_READ_PASS::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo FAT_INPLACE_PASS",
            "--step", "FAT_INPLACE_PASS::")
        raw = work / "after.img"
        run("qemu-img", "convert", "-O", "raw", str(out / "extra.qcow2"),
            str(raw))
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
        actual = subprocess.check_output(
            ["mtype", "-i", str(part), "::/HELLO.TXT"], cwd=ROOT)
        if actual != b"XYZ32_READ_PASS\n":
            raise AssertionError(f"wrong host readback: {actual!r}")
    print("FAT32 in-place overwrite: PASS")


if __name__ == "__main__":
    main()
