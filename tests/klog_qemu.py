#!/usr/bin/env python3
"""Check kernel log history, service persistence, and a live mount failure."""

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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-klog-") as temporary:
        work = Path(temporary)
        extra = work / "extra.img"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                        str(image), str(extra)], check=True)
        with extra.open("r+b") as disk:
            superblock = system_start(extra) + 1024
            disk.seek(superblock + 0x60)
            features = struct.unpack("<I", disk.read(4))[0]
            if not features & 2:
                raise ValueError("source SYSTEM lacks FILETYPE")
            disk.seek(superblock + 0x60)
            disk.write(struct.pack("<I", features & ~2))
            disk.seek(superblock + 0x68)
            disk.write(bytes.fromhex("0123456789abcdef0123456789abcdef"))

        out = work / "qemu"
        result = subprocess.run(
            [sys.executable, "tests/qemu_serial_dialogue.py",
             "--image", str(image), "--extra-drive", str(extra),
             "--accel", "kvm", "--cpu", "host", "--cpus", "2",
             "--timeout", "35", "--out-dir", str(out),
             "--step", "@prompt::mount /dev/sdb2 /mnt",
             "--step", "@prompt::dmesg",
             "--step", "FILETYPE feature required for writable mount::",
             "--step", "@prompt::sleep 1",
             "--step", "@prompt::cat /var/log/kernel.log",
             "--step", "FILETYPE feature required for writable mount::",
             "--step", "@prompt::svc restart system:klogd",
             "--step", "restart requested::",
             "--step", "@prompt::sleep 1",
             "--step", '@prompt::grep -c "grub says" /var/log/kernel.log',
             "--step", "@line:1::"],
            capture_output=True, text=True)
        raw_log = (out / "serial.log").read_bytes()
        log = raw_log.decode(errors="replace")
        if result.returncode:
            raise RuntimeError(result.stdout + result.stderr + log[-3000:])
        if b"\r\r\n" in raw_log or b" uhci: initial scan:" not in raw_log:
            raise RuntimeError("serial newline or dmesg source regression")
        bad_root = work / "bad-root.img"
        subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                        str(image), str(bad_root)], check=True)
        with bad_root.open("r+b") as disk:
            disk.seek(system_start(bad_root) + 1024 + 0x60)
            features = struct.unpack("<I", disk.read(4))[0]
            disk.seek(-4, 1)
            disk.write(struct.pack("<I", features & ~2))
        early = work / "early"
        result = subprocess.run(
            [sys.executable, "tests/qemu_serial_dialogue.py",
             "--image", str(bad_root), "--accel", "kvm", "--cpu", "host",
             "--cpus", "2", "--timeout", "25", "--out-dir", str(early),
             "--step", "FILETYPE feature required for writable mount::",
             "--step", "[ PANIC ] mount root uuid::"],
            capture_output=True, text=True)
        if result.returncode:
            early_log = (early / "serial.log").read_text(errors="replace")
            raise RuntimeError(result.stdout + result.stderr + early_log[-3000:])
    print("klog history, mount errors, serial output, restart cursor: PASS")


if __name__ == "__main__":
    main()
