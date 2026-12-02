#!/usr/bin/env python3
"""Grow and shrink FAT32 files, including zero-filled exposed bytes."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat


ROOT = Path(__file__).resolve().parents[1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-resize-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::truncate /mnt/HELLO.TXT 4097",
            "--step", "@prompt::wc -c /mnt/HELLO.TXT",
            "--step", "4097::truncate /mnt/HELLO.TXT 5",
            "--step", "@prompt::truncate /mnt/HELLO.TXT 10",
            "--step", "@prompt::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo FAT_RESIZE_PASS",
            "--step", "FAT_RESIZE_PASS::")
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
        if actual != b"FAT32\x00\x00\x00\x00\x00":
            raise AssertionError(f"wrong zero-fill: {actual!r}")
    print("FAT32 resize: PASS")


if __name__ == "__main__":
    main()
