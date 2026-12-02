#!/usr/bin/env python3
"""Check FAT directory timestamps written by the target and read by Linux."""

import argparse
from pathlib import Path
import struct
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-time-") as temp:
        work = Path(temp)
        disk = make_disk(work, make_fat(work), "disk.img")
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "60", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::touch -t 204001020304.06 /mnt/TIME.TXT && echo TOUCH_OK",
            "--step", "TOUCH_OK::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo FAT_TIME_PASS",
            "--step", "FAT_TIME_PASS::")
        raw = work / "after.img"
        run("qemu-img", "convert", "-O", "raw", str(out / "extra.qcow2"),
            str(raw))
        with raw.open("rb") as file:
            file.seek(PART_START * 512)
            boot = file.read(512)
            reserved = struct.unpack_from("<H", boot, 14)[0]
            fat_count = boot[16]
            fat_sectors = struct.unpack_from("<I", boot, 36)[0]
            root_cluster = struct.unpack_from("<I", boot, 44)[0]
            root_sector = reserved + fat_count * fat_sectors + root_cluster - 2
            file.seek((PART_START + root_sector) * 512)
            directory = file.read(512)
        entry = next((directory[i:i + 32] for i in range(0, 512, 32)
                      if directory[i:i + 11] == b"TIME    TXT"), None)
        if entry is None:
            raise AssertionError("TIME.TXT missing after sync")
        date = (2040 - 1980) << 9 | 1 << 5 | 2
        clock = 3 << 11 | 4 << 5 | 3
        if struct.unpack_from("<HH", entry, 22) != (clock, date):
            raise AssertionError("FAT write timestamp differs from 2040-01-02 03:04:06")
        if struct.unpack_from("<H", entry, 18)[0] != date:
            raise AssertionError("FAT access date differs from 2040-01-02")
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
    print("FAT32 timestamps: PASS")


if __name__ == "__main__":
    main()
