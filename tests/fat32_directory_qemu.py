#!/usr/bin/env python3
"""Create and remove FAT32 directories, then validate the disk from Linux."""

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
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-dir-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        disk = make_disk(work, fat, "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::mkdir /mnt/NEWDIR",
            "--step", "@prompt::printf CHILD > /mnt/NEWDIR/child.txt",
            "--step", "@prompt::rmdir /mnt/NEWDIR",
            "--step", "Directory not empty::rm /mnt/NEWDIR/child.txt",
            "--step", "@prompt::rmdir /mnt/NEWDIR",
            "--step", "@prompt::mkdir /mnt/中文目录",
            "--step", "@prompt::printf UTF8 > /mnt/中文目录/子文件.txt",
            "--step", "@prompt::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::cat /mnt/中文目录/子文件.txt",
            "--step", "UTF8::umount /mnt",
            "--step", "@prompt::echo FAT_DIR_PASS",
            "--step", "FAT_DIR_PASS::")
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
        if subprocess.run(["mdir", "-i", str(part), "::/NEWDIR"],
                          cwd=ROOT, stdout=subprocess.DEVNULL,
                          stderr=subprocess.DEVNULL).returncode == 0:
            raise AssertionError("removed directory remains visible")
    print("FAT32 directory lifecycle: PASS")


if __name__ == "__main__":
    main()
