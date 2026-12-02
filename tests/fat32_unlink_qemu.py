#!/usr/bin/env python3
"""Delete and reuse FAT32 names, then check the image from Linux."""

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
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-unlink-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::rm /mnt/BIG.BIN",
            "--step", "@prompt::rm /mnt/中文文件.txt",
            "--step", "@prompt::printf REUSED > /mnt/中文文件.txt",
            "--step", "@prompt::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::cat /mnt/中文文件.txt",
            "--step", "REUSED::umount /mnt",
            "--step", "@prompt::echo FAT_UNLINK_PASS",
            "--step", "FAT_UNLINK_PASS::")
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
        if subprocess.run(["mtype", "-i", str(part), "::/BIG.BIN"],
                          cwd=ROOT, stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0:
            raise AssertionError("deleted BIG.BIN remains visible")
        actual = subprocess.check_output(
            ["mtype", "-i", str(part), "::/中文文件.txt"], cwd=ROOT)
        if actual != b"REUSED":
            raise AssertionError(f"wrong host readback: {actual!r}")
    print("FAT32 unlink: PASS")


if __name__ == "__main__":
    main()
