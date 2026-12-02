#!/usr/bin/env python3
"""Inject persistent FAT32 writeback EIO and check bounded failure."""

import argparse
from pathlib import Path
import subprocess
import sys
import tempfile

from fat32_inplace_qemu import PART_START, PART_SECTORS, run
from fat32_read_qemu import make_disk, make_fat


ROOT = Path(__file__).resolve().parents[1]


def compile_probe(work, source="tests/fat32_write_fault_probe.c"):
    key = subprocess.check_output(
        ["make", "-s", "--eval", "show-key:;@echo $(BUILD_CONFIG)",
         "show-key"], cwd=ROOT, text=True).strip()
    gcc_include = subprocess.check_output(
        ["gcc", "-print-file-name=include"], text=True).strip()
    libgcc = subprocess.check_output(
        ["gcc", "-print-libgcc-file-name"], text=True).strip()
    obj = work / "probe.o"
    elf = work / "probe"
    run("gcc", "-O2", "-o", str(obj), "-nostdinc",
        "-isystem", "target/sysroot/newlib/include", "-isystem", gcc_include,
        "-D__osx64__", "-Iusr/newlib/include", "-Iusr/include", "-m64",
        "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-stack-protector",
        "-mcmodel=large", "-mno-avx", "-mmmx", "-msse", "-mstackrealign",
        "-c", source)
    user_obj = ROOT / "target/build" / key / "usr/obj"
    run("ld", "-m", "elf_x86_64", "--entry=_user_start", "-o", str(elf),
        str(user_obj / "newlib/crt0.o"),
        str(user_obj / "newlib/syscalls.o"), str(obj),
        str(user_obj / "pub/sysapi.o"),
        "target/sysroot/newlib/lib/libm.a",
        "target/sysroot/newlib/lib/libc.a", libgcc)
    return elf


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True)
    args = parser.parse_args()
    image = args.image.resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-fat32-fault-") as temp:
        work = Path(temp)
        probe = compile_probe(work)
        fat = make_fat(work)
        run("mcopy", "-i", str(fat), str(probe), "::/PROBE")
        disk = make_disk(work, fat, "disk.img")
        config = work / "blkdebug.conf"
        config.write_text('[inject-error]\nevent = "write_aio"\n'
                          'iotype = "write"\nerrno = "5"\n')
        out = work / "qemu"
        try:
            run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--extra-blkdebug-config", str(config),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out),
            "--step", "@prompt::mount /dev/sdb1 /mnt",
            "--step", "@prompt::/mnt/PROBE",
            "--step", "@line:FAT_WRITE_FAILED::",
            "--step", "@line:OTHER_DISK_OK::",
            "--step", "@prompt::echo FAT_FAULT_PASS",
            "--step", "FAT_FAULT_PASS::",
            "--reject", "FAT_WRITE_SETUP_FAIL",
            "--reject", "FAT_WRITE_FAULT_MISSED",
            "--reject", "OTHER_DISK_FAIL")
        except subprocess.CalledProcessError:
            print((out / "serial.log").read_text(errors="replace")[-3000:])
            raise
        raw = out / "extra.raw"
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
        actual = subprocess.check_output(
            ["mtype", "-i", str(part), "::/HELLO.TXT"], cwd=ROOT)
        if actual != b"FAT32_READ_PASS\n":
            raise AssertionError(f"failed write changed disk contents: {actual!r}")
    print("FAT32 write fault: PASS")


if __name__ == "__main__":
    main()
