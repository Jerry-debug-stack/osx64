#!/usr/bin/env python3
"""Check a user-supplied Windows-formatted FAT32 volume in QEMU.

The fixture is a raw partition image or an MBR disk with one FAT32 partition.
It must contain WINTEST.TXT with WINDOWS_FAT32_PASS and 中文文件.txt with
WINDOWS_UTF8_PASS.
The script never edits the supplied image; QEMU writes only to a temporary
overlay.
"""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PART_START = 2048 * 512


def run(*args, **kwargs):
    return subprocess.run(args, cwd=ROOT, check=True, **kwargs)


def volume_extent(source):
    disk_size = source.stat().st_size
    if disk_size < 512 or disk_size % 512:
        raise ValueError("fixture size must be divisible by 512")
    with source.open("rb") as file:
        first = file.read(512)
        if first[510:512] != b"\x55\xaa":
            raise ValueError("fixture has no boot-sector or MBR signature")
        if (struct.unpack_from("<H", first, 11)[0] == 512 and
                struct.unpack_from("<H", first, 22)[0] == 0 and
                struct.unpack_from("<I", first, 36)[0] != 0):
            offset, size, boot = 0, disk_size, first
        else:
            entries = []
            for index in range(4):
                entry = first[446 + index * 16:462 + index * 16]
                if entry[4] in (0x0b, 0x0c):
                    start, count = struct.unpack_from("<II", entry, 8)
                    entries.append((start * 512, count * 512))
            if len(entries) != 1:
                raise ValueError("MBR fixture must have exactly one FAT32 partition")
            offset, size = entries[0]
            if offset < 512 or size == 0 or offset + size > disk_size:
                raise ValueError("MBR FAT32 partition lies outside fixture")
            file.seek(offset)
            boot = file.read(512)
    if size < 64 * 1024 * 1024 or size > 1024 * 1024 * 1024:
        raise ValueError("FAT32 partition must be 64 MiB to 1 GiB")
    if boot[510:512] != b"\x55\xaa" or struct.unpack_from("<H", boot, 11)[0] != 512:
        raise ValueError("FAT32 partition needs a 512-byte-sector boot sector")
    if struct.unpack_from("<H", boot, 22)[0] or not struct.unpack_from("<I", boot, 36)[0]:
        raise ValueError("fixture is not FAT32")
    sectors = struct.unpack_from("<I", boot, 32)[0]
    if sectors == 0 or sectors * 512 > size:
        raise ValueError("fixture boot sector exceeds image size")
    return offset, size


def wrap_partition(source, disk):
    offset, size = volume_extent(source)
    with disk.open("wb") as target:
        target.truncate(PART_START + size)
    with disk.open("r+b") as target, source.open("rb") as file:
        mbr = bytearray(512)
        mbr[446 + 4] = 0x0c
        struct.pack_into("<II", mbr, 446 + 8, PART_START // 512, size // 512)
        mbr[510:512] = b"\x55\xaa"
        target.write(mbr)
        target.seek(PART_START)
        file.seek(offset)
        left = size
        while left:
            chunk = file.read(min(left, 1024 * 1024))
            if not chunk:
                raise RuntimeError("short fixture")
            target.write(chunk)
            left -= len(chunk)
    return size


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True,
                        help="osx64 boot image")
    parser.add_argument("--fixture", type=Path, required=True,
                        help="raw Windows FAT32 partition or MBR disk image")
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    fixture = args.fixture.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-windows-") as temp:
        work = Path(temp)
        disk = work / "fixture-disk.img"
        partition_size = wrap_partition(fixture, disk)
        out = work / "qemu"
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "60", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::ls /mnt",
            "--step", "中文文件.txt::cat /mnt/中文文件.txt",
            "--step", "@line:WINDOWS_UTF8_PASS::cat /mnt/WINTEST.TXT",
            "--step", "@line:WINDOWS_FAT32_PASS::echo OSX64_WINDOWS_WRITE_PASS > /mnt/OSX64WR.TXT",
            "--step", "@prompt::sync",
            "--step", "@prompt::umount /mnt",
            "--step", "@prompt::echo WINDOWS_FIXTURE_DONE",
            "--step", "WINDOWS_FIXTURE_DONE::")
        after = work / "after.img"
        run("qemu-img", "convert", "-O", "raw",
            str(out / "extra.qcow2"), str(after))
        part = work / "after-part.img"
        with after.open("rb") as source, part.open("wb") as target:
            source.seek(PART_START)
            left = partition_size
            while left:
                chunk = source.read(min(left, 1024 * 1024))
                if not chunk:
                    raise RuntimeError("short QEMU disk")
                target.write(chunk)
                left -= len(chunk)
        run("fsck.fat", "-n", str(part))
        contents = subprocess.check_output(
            ["mtype", "-i", str(part), "::/OSX64WR.TXT"], cwd=ROOT)
        if b"OSX64_WINDOWS_WRITE_PASS" not in contents:
            raise AssertionError("osx64 write not visible through mtools")
    print("supplied FAT32 fixture QEMU: PASS (origin is caller supplied)")


if __name__ == "__main__":
    main()
