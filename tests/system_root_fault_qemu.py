#!/usr/bin/env python3
"""Inject SYSTEM inode and directory read errors before root promotion."""

import argparse
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


SECTOR_BYTES = 512
CACHE_BLOCK_BYTES = 4096


def root_sectors(image):
    with image.open("rb") as disk:
        disk.seek(446 + 16)  # The current image places SYSTEM in MBR entry 2.
        entry = disk.read(16)
        start_sector, sector_count = struct.unpack_from("<II", entry, 8)
        if entry[4] != 0x83 or not start_sector or not sector_count:
            raise ValueError("expected SYSTEM ext2 in MBR entry 2")
        partition_start = start_sector * SECTOR_BYTES
        disk.seek(partition_start + 1024)
        superblock = disk.read(1024)
        if struct.unpack_from("<H", superblock, 56)[0] != 0xEF53:
            raise ValueError("SYSTEM is not ext2")
        block_size = 1024 << struct.unpack_from("<I", superblock, 24)[0]
        inode_size = struct.unpack_from("<H", superblock, 88)[0] or 128
        descriptor_block = 2 if block_size == 1024 else 1
        disk.seek(partition_start + descriptor_block * block_size)
        group = disk.read(32)
        inode_table = struct.unpack_from("<I", group, 8)[0]
        # Inode 2 is the root directory; inode 1 occupies the first slot.
        disk.seek(partition_start + inode_table * block_size + inode_size)
        root = disk.read(inode_size)
        if len(root) != inode_size or struct.unpack_from("<H", root)[0] & 0xF000 != 0x4000:
            raise ValueError("could not locate SYSTEM root inode")
        root_block = struct.unpack_from("<I", root, 40)[0]
        if not root_block:
            raise ValueError("SYSTEM root directory has no first data block")

    def cache_sector(byte_offset):
        # block_cache_read() fills a whole 4 KiB block. blkdebug's sector
        # filter matches the *start* of that disk request, not any sector
        # covered by it.
        return (byte_offset // CACHE_BLOCK_BYTES) * CACHE_BLOCK_BYTES // SECTOR_BYTES

    inode_sector = cache_sector(partition_start + inode_table * block_size)
    directory_sector = cache_sector(partition_start + root_block * block_size)
    if inode_sector == directory_sector:
        raise ValueError("root inode and directory share a cache block")
    return inode_sector, directory_sector


def check_failure(image, work, name, sector, expected, timeout):
    config = work / f"{name}.blkdebug"
    config.write_text('[inject-error]\nevent = "read_aio"\n'
                      'iotype = "read"\nerrno = "5"\n'
                      f'sector = "{sector}"\n')
    out = work / name
    command = [sys.executable, "tests/qemu_serial_dialogue.py",
               "--image", str(image), "--blkdebug-config", str(config),
               "--accel", os.environ.get("QEMU_ACCEL", "kvm"),
               "--cpu", os.environ.get("QEMU_CPU", "host"),
               "--cpus", "2", "--timeout", str(timeout),
               "--out-dir", str(out), "--step", f"{expected}::"]
    result = subprocess.run(command, capture_output=True, text=True)
    log = (out / "serial.log").read_text(errors="replace") if (out / "serial.log").exists() else ""
    if result.returncode or "[ AHCI  ] port 0 error" not in log or expected not in log:
        raise RuntimeError(f"{name}: {result.stdout}{result.stderr}\n{log[-3000:]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    parser.add_argument("--timeout", type=float, default=30)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    inode_sector, directory_sector = root_sectors(image)
    with tempfile.TemporaryDirectory(prefix="osx64-root-fault-") as temporary:
        work = Path(temporary)
        check_failure(image, work, "root-inode", inode_sector,
                      "[ PANIC ] mount root uuid", args.timeout)
        check_failure(image, work, "root-directory", directory_sector,
                      "[ PANIC ] cannot prepare SYSTEM directory", args.timeout)
    print("SYSTEM root I/O fault handling: PASS")


if __name__ == "__main__":
    main()
