#!/usr/bin/env python3
"""FAT32/VFAT interoperability and corrupt-chain tests, outside main Makefile."""

import argparse
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PARTITION_START = 2048
PARTITION_SECTORS = 131072


def run(*args):
    subprocess.run(args, check=True, cwd=ROOT)


def make_fat(work):
    fat = work / "fat.img"
    with fat.open("wb") as file:
        file.truncate(PARTITION_SECTORS * 512)
    run("mkfs.fat", "-F", "32", "-n", "FATTEST", str(fat))
    (work / "known.txt").write_text("FAT32_READ_PASS\n")
    (work / "中文文件.txt").write_text("FAT32_UTF8_PASS\n")
    (work / "BIG.BIN").write_bytes(b"A" * 8192)
    run("mcopy", "-i", str(fat), str(work / "known.txt"), "::/HELLO.TXT")
    run("mmd", "-i", str(fat), "::/SUBDIR")
    run("mcopy", "-i", str(fat), str(work / "known.txt"),
        "::/SUBDIR/known.txt")
    run("mcopy", "-i", str(fat), str(work / "中文文件.txt"),
        "::/中文文件.txt")
    run("mcopy", "-i", str(fat), str(work / "BIG.BIN"), "::/BIG.BIN")
    return fat


def make_disk(work, fat, name, gpt=False):
    disk = work / name
    with disk.open("wb") as file:
        file.truncate(80 * 1024 * 1024)
    if gpt:
        run("sgdisk", "--zap-all", f"--new=1:{PARTITION_START}:133119",
            "--typecode=1:ef00", str(disk))
    else:
        with disk.open("r+b") as file:
            mbr = bytearray(512)
            mbr[450] = 0x0c
            struct.pack_into("<II", mbr, 454, PARTITION_START,
                             PARTITION_SECTORS)
            mbr[510:512] = b"\x55\xaa"
            file.write(mbr)
    with disk.open("r+b") as target, fat.open("rb") as source:
        target.seek(PARTITION_START * 512)
        shutil.copyfileobj(source, target, 1024 * 1024)
    return disk


def qemu(image, disk, out, *steps):
    args = [sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "50", "--out-dir", str(out)]
    for step in steps:
        args.extend(("--step", step))
    run(*args)


def corrupt_cycle(fat):
    with fat.open("r+b") as file:
        boot = file.read(512)
        reserved = struct.unpack_from("<H", boot, 14)[0]
        fats = boot[16]
        fat_size = struct.unpack_from("<I", boot, 36)[0]
        data_start = reserved + fats * fat_size
        file.seek(data_start * 512)
        directory = file.read(512)
        entry = next(directory[i:i + 32] for i in range(0, 512, 32)
                     if directory[i:i + 11] == b"BIG     BIN")
        cluster = ((struct.unpack_from("<H", entry, 20)[0] << 16) |
                   struct.unpack_from("<H", entry, 26)[0])
        for copy in range(fats):
            file.seek((reserved + copy * fat_size) * 512 + cluster * 4)
            file.write(struct.pack("<I", cluster))


def corrupt_lfn(fat):
    with fat.open("r+b") as file:
        boot = file.read(512)
        reserved = struct.unpack_from("<H", boot, 14)[0]
        fat_size = struct.unpack_from("<I", boot, 36)[0]
        data_start = reserved + boot[16] * fat_size
        root_cluster = struct.unpack_from("<I", boot, 44)[0]
        root_offset = (data_start + root_cluster - 2) * 512
        file.seek(root_offset)
        directory = file.read(512)
        position = next(i for i in range(0, 512, 32)
                        if directory[i + 11] == 0x0f)
        file.seek(root_offset + position + 13)
        file.write(bytes((directory[position + 13] ^ 1,)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-") as temp:
        work = Path(temp)
        fat = make_fat(work)
        mbr = make_disk(work, fat, "mbr.img")
        qemu(image, mbr, work / "mbr-qemu",
             "@prompt::mount /dev/sdb1 /mnt",
             "@prompt::ls /mnt",
             "中文文件.txt::cat /mnt/中文文件.txt",
             "FAT32_UTF8_PASS::cat /mnt/SUBDIR/known.txt",
             "FAT32_READ_PASS::wc -c /mnt/BIG.BIN",
             "8192::cp /mnt/HELLO.TXT /mnt/new.txt",
             "@prompt::cat /mnt/new.txt",
             "FAT32_READ_PASS::umount /mnt",
             "@prompt::echo MBR_FAT_PASS",
             "MBR_FAT_PASS::")
        gpt = make_disk(work, fat, "gpt.img", gpt=True)
        qemu(image, gpt, work / "gpt-qemu",
             "@prompt::mount /dev/sdb1 /mnt",
             "@prompt::cat /mnt/HELLO.TXT",
             "FAT32_READ_PASS::umount /mnt",
             "@prompt::echo GPT_FAT_PASS",
             "GPT_FAT_PASS::")
        cycle_fat = work / "cycle-fat.img"
        shutil.copyfile(fat, cycle_fat)
        corrupt_cycle(cycle_fat)
        damaged = make_disk(work, cycle_fat, "cycle.img")
        qemu(image, damaged, work / "cycle-qemu",
             "@prompt::mount /dev/sdb1 /mnt",
             "@prompt::cat /mnt/BIG.BIN > /dev/null",
             "Exec format error::umount /mnt",
             "@prompt::echo CYCLE_REJECTED",
             "CYCLE_REJECTED::")
        lfn_fat = work / "lfn-fat.img"
        shutil.copyfile(fat, lfn_fat)
        corrupt_lfn(lfn_fat)
        damaged = make_disk(work, lfn_fat, "lfn.img")
        qemu(image, damaged, work / "lfn-qemu",
             "@prompt::mount /dev/sdb1 /mnt",
             "@prompt::ls /mnt",
             "Exec format error::umount /mnt",
             "@prompt::echo LFN_REJECTED",
             "LFN_REJECTED::")
        bad_bpb = work / "bad-bpb-fat.img"
        shutil.copyfile(fat, bad_bpb)
        with bad_bpb.open("r+b") as file:
            file.seek(11)
            file.write(struct.pack("<H", 1024))
        damaged = make_disk(work, bad_bpb, "bad-bpb.img")
        qemu(image, damaged, work / "bpb-qemu",
             "@prompt::mount /dev/sdb1 /mnt",
             "mount: /dev/sdb1 on /mnt failed (-116)::echo BPB_REJECTED",
             "BPB_REJECTED::")
    print("FAT32 MBR/GPT and damaged-input QEMU: PASS")


if __name__ == "__main__":
    main()
