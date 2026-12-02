#!/usr/bin/env python3
"""Build a disposable image to exercise newlib and UTF-8 ext2 paths."""
from pathlib import Path
import mmap
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
NEWLIB = ROOT / "target/sysroot/newlib"


def run(*command):
    subprocess.run(command, cwd=ROOT, check=True)


def main():
    run("make", "-s", "-j4", "all")
    key = subprocess.check_output(
        ["make", "-s", "--eval=show-key:;@echo $(BUILD_CONFIG)",
         "show-key"], cwd=ROOT, text=True).strip()
    gcc_include = subprocess.check_output(
        ["gcc", "-print-file-name=include"], text=True).strip()
    libgcc = subprocess.check_output(
        ["gcc", "-print-libgcc-file-name"], text=True).strip()
    with tempfile.TemporaryDirectory(prefix="osx64-unicode-") as temp:
        work = Path(temp)
        obj = work / "unicode_probe.o"
        program = work / "unicode_probe"
        run("gcc", "-O2", "-o", str(obj), "-nostdinc",
            "-isystem", str(NEWLIB / "include"), "-isystem", gcc_include,
            "-D__osx64__", "-D_GNU_SOURCE", "-Iusr/newlib/include",
            "-Iusr/include", "-m64", "-ffreestanding", "-nostdlib",
            "-fno-builtin", "-fno-stack-protector", "-mcmodel=large",
            "-mno-avx", "-mmmx", "-msse", "-mstackrealign", "-c",
            "tests/unicode_probe.c")
        base = ROOT / "target/build" / key / "usr/obj"
        run("ld", "-m", "elf_x86_64", "--entry=_user_start",
            "-o", str(program), str(base / "newlib/crt0.o"),
            str(base / "newlib/crti.o"), str(base / "newlib/syscalls.o"),
            str(obj), str(base / "pub/sysapi.o"),
            str(NEWLIB / "lib/libm.a"), str(NEWLIB / "lib/libc.a"),
            libgcc, str(base / "newlib/crtn.o"))
        stage = ROOT / "target/stage" / key / "default/image-layout"
        layout = work / "layout"
        shutil.copytree(stage, layout)
        destination = layout / "system/os/fallback/bin/unicode_probe"
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(program, destination)
        preflight = work / "unicode_preflight"
        run("sh", "tests/build_unicode_preflight.sh", str(preflight))
        shutil.copy2(preflight, destination.parent / "unicode_preflight")
        image = work / "unicode.img"
        run("bash", "./makeiso.sh", str(layout / "boot"),
            str(layout / "system"), str(image))
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--accel", "kvm", "--cpu", "host",
            "--timeout", "90", "--char-delay", "0.003",
            "--out-dir", str(work / "qemu"),
            "--step", "@prompt::unicode_preflight /persist /boot",
            "--step", "unicode preflight: clean::",
            "--step", "@prompt::unicode_probe create",
            "--step", "UNICODE_CREATE_PASS::",
            "--step", "@prompt::reboot -f",
            "--step", "@prompt::unicode_probe verify",
            "--step", "UNICODE_VERIFY_PASS::",
            "--reject", "UNICODE_FAIL")

        corrupt = work / "invalid-dirent.img"
        shutil.copyfile(image, corrupt)
        with corrupt.open("r+b") as source, mmap.mmap(
                source.fileno(), 0, access=mmap.ACCESS_WRITE) as contents:
            needle = b"basename"
            position = 0
            matches = []
            while (position := contents.find(needle, position)) >= 0:
                if position >= 8:
                    ino, reclen, namelen, typ = struct.unpack_from(
                        "<IHBB", contents, position - 8)
                    if ino and reclen == 16 and namelen == 8 and typ == 1:
                        matches.append(position)
                position += len(needle)
            if len(matches) != 1:
                raise AssertionError(f"expected one ext2 basename dirent, got {matches}")
            contents[matches[0]] = 0xff
            contents.flush()
        run(sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(corrupt), "--accel", "kvm", "--cpu", "host",
            "--timeout", "90", "--out-dir", str(work / "bad-disk-qemu"),
            "--step", "@prompt::unicode_probe bad-disk",
            "--step", "INVALID_DIRENT_PASS::",
            "--reject", "UNICODE_FAIL")
    print("Unicode QEMU: PASS")


if __name__ == "__main__":
    main()
