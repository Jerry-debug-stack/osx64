#!/usr/bin/env python3
"""An unsupported ext4 feature must not mount as writable ext2 SYSTEM."""

import argparse
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def system_start(image):
    with image.open("rb") as disk:
        disk.seek(446 + 16)
        entry = disk.read(16)
    start, count = struct.unpack_from("<II", entry, 8)
    if entry[4] != 0x83 or not start or not count:
        raise ValueError("expected SYSTEM in MBR entry 2")
    return start * 512


def reject_feature(image, work, label, field, bit):
    staged = work / f"{label}.img"
    subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                    str(image), str(staged)], check=True)
    with staged.open("r+b") as disk:
        disk.seek(system_start(staged) + 1024 + field)
        before = struct.unpack("<I", disk.read(4))[0]
        if before & bit:
            raise ValueError(f"{label} feature already set in source image")
        disk.seek(-4, 1)
        disk.write(struct.pack("<I", before | bit))
    out = work / label
    result = subprocess.run(
        [sys.executable, "tests/qemu_serial_dialogue.py",
         "--image", str(staged), "--accel", "kvm", "--cpu", "host",
         "--cpus", "2", "--timeout", "25", "--out-dir", str(out),
         "--step", "[ PANIC ] mount root uuid::"],
        capture_output=True, text=True)
    log = (out / "serial.log").read_text(errors="replace") if (out / "serial.log").exists() else ""
    if result.returncode or "[  VFS  ] SYSTEM mounted as /" in log:
        raise RuntimeError(f"{label}: {result.stdout}{result.stderr}\n{log[-2000:]}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-ext2-feature-gate-") as temporary:
        work = Path(temporary)
        # s_feature_incompat at superblock +0x60, ro_compat at +0x64.
        reject_feature(image, work, "extents", 0x60, 0x40)
        reject_feature(image, work, "metadata-csum", 0x64, 0x400)
    print("ext2 unsupported-feature gate: PASS")


if __name__ == "__main__":
    main()
