#!/usr/bin/env python3
"""Check Unicode simple-uppercase collisions on FAT32 names."""

import argparse
from pathlib import Path
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-case-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "60", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::mkdir /mnt/École",
            "--step", "@prompt::mkdir /mnt/école",
            "--step", "File exists::mkdir /mnt/𐐀",
            "--step", "@prompt::mkdir /mnt/𐐨",
            "--step", "File exists::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo FAT_CASE_PASS",
            "--step", "FAT_CASE_PASS::")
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
    print("FAT32 case collisions: PASS")


if __name__ == "__main__":
    main()
