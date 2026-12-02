#!/usr/bin/env python3
"""Append across FAT32 clusters and verify the resulting image from Linux."""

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
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-append-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        empty = work / "EMPTY.TXT"
        empty.touch()
        run("mcopy", "-i", str(fat), str(empty), "::/EMPTY.TXT")
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::printf TAIL >> /mnt/BIG.BIN",
            "--step", "@prompt::printf first >> /mnt/EMPTY.TXT",
            "--step", "@prompt::cat /mnt/BIG.BIN >> /mnt/EMPTY.TXT",
            "--step", "@prompt::wc -c /mnt/EMPTY.TXT",
            "--step", "8201::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo FAT_APPEND_PASS",
            "--step", "FAT_APPEND_PASS::")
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
        for name, expected in (
            ("BIG.BIN", b"A" * 8192 + b"TAIL"),
            ("EMPTY.TXT", b"first" + b"A" * 8192 + b"TAIL"),
        ):
            actual = subprocess.check_output(
                ["mtype", "-i", str(part), f"::/{name}"], cwd=ROOT)
            if actual != expected:
                raise AssertionError(f"wrong host readback for {name}: "
                                     f"{len(actual)} bytes")
    print("FAT32 append: PASS")


if __name__ == "__main__":
    main()
