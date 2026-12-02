"""Create a disposable GPT disk for QEMU partition-scan checks."""

import argparse
import struct
import uuid
import zlib
from pathlib import Path


def header(block_size, here, other, entries_lba, first, last, disk_guid, crc):
    data = bytearray(block_size)
    struct.pack_into("<8sIIIIQQQQ16sQIII", data, 0,
                     b"EFI PART", 0x10000, 92, 0, 0,
                     here, other, first, last, disk_guid,
                     entries_lba, 128, 128, crc)
    struct.pack_into("<I", data, 16, zlib.crc32(data[:92]))
    return data


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("output", type=Path)
    parser.add_argument("--block-size", type=int, choices=(512, 4096), default=512)
    parser.add_argument("--corrupt-primary", action="store_true")
    args = parser.parse_args()
    block_size = args.block_size
    blocks = 64 * 1024 * 1024 // block_size
    entries = bytearray(128 * 128)
    linux = uuid.UUID("0fc63daf-8483-4772-8e79-3d69d8477de4").bytes_le
    for index, (start, end) in enumerate(((2048, 3071), (4096, 5119))):
        at = index * 128
        entries[at:at + 16] = linux
        entries[at + 16:at + 32] = uuid.uuid4().bytes_le
        struct.pack_into("<QQ", entries, at + 32, start, end)
    table_sectors = len(entries) // block_size
    backup_table = blocks - 1 - table_sectors
    first_usable = 2 + table_sectors
    last_usable = backup_table - 1
    disk_guid = uuid.uuid4().bytes_le
    crc = zlib.crc32(entries)
    primary = header(block_size, 1, blocks - 1, 2, first_usable,
                     last_usable, disk_guid, crc)
    if args.corrupt_primary:
        primary[16] ^= 1
    backup = header(block_size, blocks - 1, 1, backup_table,
                    first_usable, last_usable, disk_guid, crc)
    mbr = bytearray(block_size)
    mbr[446 + 4] = 0xee
    struct.pack_into("<II", mbr, 446 + 8, 1, min(blocks - 1, 0xffffffff))
    mbr[510:512] = b"\x55\xaa"
    with args.output.open("wb") as disk:
        disk.truncate(blocks * block_size)
        for lba, data in ((0, mbr), (1, primary), (2, entries),
                          (backup_table, entries), (blocks - 1, backup)):
            disk.seek(lba * block_size)
            disk.write(data)


if __name__ == "__main__":
    main()
