#!/usr/bin/env python3
"""Fail VFAT long-name publication and directory-move dotdot update."""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat
from fat32_write_fault_qemu import compile_probe
from fat32_metadata_fault_qemu import boot_without_block_cache


ROOT = Path(__file__).resolve().parents[1]


def fat_layout(fat):
    with fat.open("rb") as volume:
        boot = volume.read(512)
    reserved = struct.unpack_from("<H", boot, 14)[0]
    fat_size = struct.unpack_from("<I", boot, 36)[0]
    return (reserved, reserved + boot[16] * fat_size,
            boot[13], struct.unpack_from("<I", boot, 44)[0])


def next_cluster(volume, reserved, cluster):
    volume.seek(reserved * 512 + cluster * 4)
    return struct.unpack("<I", volume.read(4))[0] & 0x0fffffff


def root_entries(fat, count):
    reserved, data_start, sectors_per_cluster, cluster = fat_layout(fat)
    entries = []
    with fat.open("rb") as volume:
        while len(entries) < count:
            if cluster < 2 or cluster >= 0x0ffffff8:
                raise ValueError("root directory ended before target slot")
            sector = data_start + (cluster - 2) * sectors_per_cluster
            volume.seek(sector * 512)
            data = volume.read(sectors_per_cluster * 512)
            for offset in range(0, len(data), 32):
                entries.append((data[offset:offset + 32],
                                sector + offset // 512))
                if len(entries) == count:
                    break
            cluster = next_cluster(volume, reserved, cluster)
    return entries


def make_lfn_case(work, probe):
    fat = make_fat(work)
    for i in range(25):
        run("mcopy", "-i", str(fat), str(work / "known.txt"),
            f"::/F{i:02d}.TXT")
    run("mcopy", "-i", str(fat), str(probe), "::/PROBE")
    entries = root_entries(fat, 18)
    for index, serial in enumerate(range(7, 11), 13):
        if entries[index][0][:11] != f"F{serial:02d}     TXT".encode():
            raise ValueError("unexpected root slot before LFN fault")
        run("mdel", "-i", str(fat), f"::/F{serial:02d}.TXT")
    entries = root_entries(fat, 18)
    if any(entries[i][0][0] != 0xe5 for i in range(13, 17)):
        raise ValueError("LFN target slots were not freed")
    if entries[12][0][0] in (0, 0xe5) or entries[17][0][0] in (0, 0xe5):
        raise ValueError("LFN run must not be at end of directory")
    # The long name uses three LFN slots and one short slot. The last slot
    # begins in a second sector, so its EIO leaves partial LFN metadata.
    if entries[13][1] == entries[16][1]:
        raise ValueError("LFN slots did not cross a sector boundary")
    return fat, PART_START + entries[16][1]


def make_rename_case(work, probe):
    fat = make_fat(work)
    run("mmd", "-i", str(fat), "::/MOVE")
    run("mmd", "-i", str(fat), "::/DEST")
    (work / "inner.txt").write_text("INNER\n")
    run("mcopy", "-i", str(fat), str(work / "inner.txt"),
        "::/MOVE/INNER.TXT")
    run("mcopy", "-i", str(fat), str(probe), "::/PROBE")
    entries = root_entries(fat, 10)
    entry = next((item for item, _ in entries
                  if item[:11] == b"MOVE       "), None)
    if entry is None:
        raise ValueError("MOVE directory not found")
    cluster = (struct.unpack_from("<H", entry, 20)[0] << 16 |
               struct.unpack_from("<H", entry, 26)[0])
    _, data_start, sectors_per_cluster, _ = fat_layout(fat)
    return fat, PART_START + data_start + (cluster - 2) * sectors_per_cluster


def run_case(image, work, name, fat, sector):
    disk = make_disk(work, fat, f"{name}.img")
    config = work / f"{name}.blkdebug"
    config.write_text('[inject-error]\nevent = "write_aio"\n'
                      'iotype = "write"\nerrno = "5"\n'
                      f'sector = "{sector}"\n')
    out = work / f"{name}-qemu"
    success = ("FAT_LFN_WRITE_FAILED" if name == "lfn" else
               "FAT_RENAME_WRITE_FAILED")
    steps = ["@prompt::mount /dev/sdb1 /mnt",
             "@prompt::cat /sys/block_cache/mode",
             f"@line:0::/mnt/PROBE {name}",
             f"@line:{success}::"]
    if name == "rename":
        steps.append("@line:FAT_RENAME_ROLLBACK_OK::")
    steps += ["@line:FAT_NAMESPACE_GATE_OK::",
              "@line:FAT_NAMESPACE_READ_OK::",
              "@prompt::echo NAMESPACE_FAULT_PASS",
              "@line:NAMESPACE_FAULT_PASS::"]
    command = [sys.executable, "tests/qemu_serial_dialogue.py",
               "--image", str(image), "--extra-drive", str(disk),
               "--extra-blkdebug-config", str(config),
               "--accel", "kvm", "--cpu", "host", "--cpus", "2",
               "--timeout", "90", "--keep-overlays", "--out-dir", str(out)]
    for step in steps:
        command += ["--step", step]
    try:
        run(*command)
    except subprocess.CalledProcessError:
        print((out / "serial.log").read_text(errors="replace")[-3000:])
        raise

    part = work / f"{name}-after-part.img"
    with (out / "extra.raw").open("rb") as source, part.open("wb") as target:
        source.seek(PART_START * 512)
        left = PART_SECTORS * 512
        while left:
            chunk = source.read(min(left, 1024 * 1024))
            if not chunk:
                raise RuntimeError("short QEMU disk")
            target.write(chunk)
            left -= len(chunk)
    if subprocess.check_output(["mtype", "-i", str(part), "::/HELLO.TXT"],
                               cwd=ROOT) != b"FAT32_READ_PASS\n":
        raise AssertionError("fault changed existing file")
    if name == "rename":
        run("fsck.fat", "-n", str(part))
        if subprocess.check_output(
                ["mtype", "-i", str(part), "::/MOVE/INNER.TXT"],
                cwd=ROOT) != b"INNER\n":
            raise AssertionError("failed directory move lost source")
    else:
        # Partial LFN entries are recoverable by offline fsck; the runtime
        # mount is gated after EIO so no further metadata is written to them.
        report = subprocess.run(["fsck.fat", "-n", str(part)],
                                capture_output=True, text=True)
        print(f"LFN offline fsck exit={report.returncode}: "
              f"{(report.stdout + report.stderr).strip()[-300:]}")
        if subprocess.run(["mtype", "-i", str(part),
                           "::/abcdefghijklmnopqrstuvwxyzabcdefghi"],
                          cwd=ROOT, capture_output=True).returncode == 0:
            raise AssertionError("incomplete long name became visible")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-namespace-fault-") as temporary:
        work = Path(temporary)
        boot = boot_without_block_cache(image, work)
        probe = compile_probe(work, "tests/fat32_namespace_fault_probe.c")
        for name, factory in (("lfn", make_lfn_case),
                              ("rename", make_rename_case)):
            case_dir = work / name
            case_dir.mkdir()
            fat, sector = factory(case_dir, probe)
            run_case(boot, case_dir, name, fat, sector)
    print("FAT32 namespace fault handling: PASS")


if __name__ == "__main__":
    main()
