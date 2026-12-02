#!/usr/bin/env python3
"""Exercise target mkfs and ext inode timestamps on disposable KVM disks."""

from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[1]
PART_START = 2048 * 512
PART_SIZE = 64 * 1024 * 1024
DISK_SIZE = PART_START + PART_SIZE


def run(*args, **kwargs):
    return subprocess.run(args, cwd=ROOT, check=True, **kwargs)


def compile_probe(work):
    key = subprocess.check_output(
        ["make", "-s", "--eval", "show-key:;@echo $(BUILD_CONFIG)",
         "show-key"], cwd=ROOT, text=True).strip()
    gcc_include = subprocess.check_output(
        ["gcc", "-print-file-name=include"], text=True).strip()
    libgcc = subprocess.check_output(
        ["gcc", "-print-libgcc-file-name"], text=True).strip()
    obj = work / "probe.o"
    elf = work / "PROBE"
    run("gcc", "-O2", "-o", str(obj), "-nostdinc",
        "-isystem", "target/sysroot/newlib/include", "-isystem", gcc_include,
        "-D__osx64__", "-Iusr/newlib/include", "-Iusr/include", "-m64",
        "-ffreestanding", "-nostdlib", "-fno-builtin", "-fno-stack-protector",
        "-mcmodel=large", "-mno-avx", "-mmmx", "-msse", "-mstackrealign",
        "-c", "tests/ext2_time_probe.c")
    user_obj = ROOT / "target/build" / key / "usr/obj"
    run("ld", "-m", "elf_x86_64", "--entry=_user_start", "-o", str(elf),
        str(user_obj / "newlib/crt0.o"), str(user_obj / "newlib/syscalls.o"),
        str(obj), str(user_obj / "pub/sysapi.o"),
        "target/sysroot/newlib/lib/libm.a",
        "target/sysroot/newlib/lib/libc.a", libgcc)
    return elf


def blank_disk(path):
    with path.open("wb") as file:
        file.truncate(DISK_SIZE)
    with path.open("r+b") as file:
        mbr = bytearray(512)
        mbr[446 + 4] = 0x83
        struct.pack_into("<II", mbr, 446 + 8, 2048, PART_SIZE // 512)
        mbr[510:512] = b"\x55\xaa"
        file.write(mbr)


def dialogue(image, disk, out, *steps, rejects=()):
    args = [sys.executable, "tests/qemu_serial_dialogue.py",
            "--image", str(image), "--extra-drive", str(disk),
            "--accel", "kvm", "--cpu", "host", "--cpus", "2",
            "--timeout", "90", "--keep-overlays", "--out-dir", str(out)]
    for step in steps:
        args.extend(("--step", step))
    for reject in rejects:
        args.extend(("--reject", reject))
    run(*args)
    return out / "extra.qcow2"


def raw_overlay(overlay, path):
    run("qemu-img", "convert", "-O", "raw", str(overlay), str(path))
    return path


def extract_part(disk, path):
    with disk.open("rb") as source, path.open("wb") as target:
        source.seek(PART_START)
        left = PART_SIZE
        while left:
            chunk = source.read(min(left, 1024 * 1024))
            if not chunk:
                raise RuntimeError("short virtual disk")
            target.write(chunk)
            left -= len(chunk)
    return path


def fsck(part):
    run("e2fsck", "-fn", str(part))


def check_disk_timestamps(part):
    with part.open("rb") as file:
        file.seek(1024)
        sb = file.read(1024)
        block_size = 1024 << struct.unpack_from("<I", sb, 0x18)[0]
        inode_size = struct.unpack_from("<H", sb, 0x58)[0]
        file.seek((2 if block_size == 1024 else 1) * block_size + 8)
        table = struct.unpack("<I", file.read(4))[0]

        def inode(number):
            file.seek(table * block_size + (number - 1) * inode_size)
            return file.read(inode_size)

        root = inode(2)
        file.seek(struct.unpack_from("<I", root, 0x28)[0] * block_size)
        directory = file.read(block_size)
        number = None
        offset = 0
        while offset + 8 <= block_size:
            ino, length, name_len = struct.unpack_from("<IHB", directory, offset)
            if length < 8 or offset + length > block_size:
                raise AssertionError("invalid root directory entry")
            if ino and directory[offset + 8:offset + 8 + name_len] == b"TIME.TXT":
                number = ino
                break
            offset += length
        if number is None:
            raise AssertionError("TIME.TXT missing from disk")
        data = inode(number)
    if struct.unpack_from("<H", data, 0x80)[0] < 16:
        raise AssertionError("missing extended timestamp fields")

    def decode(low, extra):
        signed_low = low if low < 0x80000000 else low - (1 << 32)
        return signed_low + ((extra & 3) << 32)

    atime = decode(struct.unpack_from("<I", data, 0x08)[0],
                   struct.unpack_from("<I", data, 0x8C)[0])
    mtime = decode(struct.unpack_from("<I", data, 0x10)[0],
                   struct.unpack_from("<I", data, 0x88)[0])
    if (atime, mtime) != (-123456789, 4300000000):
        raise AssertionError(f"wrong on-disk timestamp: {atime}, {mtime}")


def add_probe(disk, part, probe, output):
    run("debugfs", "-w", "-R", f"write {probe} /PROBE", str(part))
    shutil.copyfile(disk, output)
    with output.open("r+b") as target, part.open("rb") as source:
        target.seek(PART_START)
        while chunk := source.read(1024 * 1024):
            target.write(chunk)
    return output


def format_on_target(image, work, extended):
    label = "extended" if extended else "legacy"
    blank = work / f"{label}-blank.img"
    blank_disk(blank)
    option = "--ext-time " if extended else ""
    overlay = dialogue(
        image, blank, work / f"{label}-mkfs",
        f"@prompt::mkfs.ext2 {option}/dev/sdb1",
        "Enter block size::1024",
        "ext2 filesystem created successfully::",
        rejects=("Formatting failed",))
    disk = raw_overlay(overlay, work / f"{label}-formatted.img")
    part = extract_part(disk, work / f"{label}-part.img")
    with part.open("rb") as file:
        file.seek(1024)
        superblock = file.read(1024)
    inode_size = struct.unpack_from("<H", superblock, 0x58)[0]
    features = struct.unpack_from("<I", superblock, 0x64)[0]
    expected = (256, 0x40) if extended else (128, 0)
    if (inode_size, features & 0x40) != expected:
        raise AssertionError(f"{label}: wrong inode format")
    fsck(part)
    return disk, part


def reject_bad_extension(image, disk, work, name, offset, data):
    bad = work / f"{name}.img"
    shutil.copyfile(disk, bad)
    with bad.open("r+b") as file:
        file.seek(offset)
        file.write(data)
    out = work / name
    dialogue(image, bad, out,
             "@prompt::mount /dev/sdb1 /mnt && echo MALFORMED_ACCEPTED",
             "@prompt::echo BAD_EXTENSION_REJECTED",
             "BAD_EXTENSION_REJECTED::")
    lines = (out / "serial.log").read_text(errors="replace").replace("\r", "").splitlines()
    if any(line.strip() == "MALFORMED_ACCEPTED" for line in lines):
        raise AssertionError(f"{name}: malformed ext volume mounted")


def main():
    if len(sys.argv) != 2:
        raise SystemExit("usage: ext2_extended_time_qemu.py IMAGE")
    image = Path(sys.argv[1]).resolve(strict=True)
    with tempfile.TemporaryDirectory(prefix="osx64-ext-time-") as temp:
        work = Path(temp)
        probe = compile_probe(work)
        disk, part = format_on_target(image, work, True)
        reject_bad_extension(image, disk, work, "bad-super-extra",
                             PART_START + 1024 + 0x15C, b"\0\0")
        with disk.open("rb") as file:
            file.seek(PART_START + 1024)
            sb = file.read(1024)
            block_size = 1024 << struct.unpack_from("<I", sb, 0x18)[0]
            file.seek(PART_START + (2 if block_size == 1024 else 1) * block_size + 8)
            inode_table = struct.unpack("<I", file.read(4))[0]
        reject_bad_extension(image, disk, work, "bad-inode-extra",
                             PART_START + inode_table * block_size + 256 + 128,
                             b"\0\0")
        with_probe = add_probe(disk, part, probe, work / "extended-probe.img")
        overlay = dialogue(
            image, with_probe, work / "extended-write",
            "@prompt::mount /dev/sdb1 /mnt",
            "@prompt::/mnt/PROBE write", "EXT_TIME_WRITE_OK::",
            rejects=("TIME_MISMATCH", "time/fsync"))
        after = raw_overlay(overlay, work / "extended-after.img")
        after_part = extract_part(after, work / "extended-after-part.img")
        check_disk_timestamps(after_part)
        fsck(after_part)
        repaired = work / "extended-e2fsck-write.img"
        shutil.copyfile(after_part, repaired)
        checked = subprocess.run(["e2fsck", "-fy", str(repaired)],
                                 cwd=ROOT, check=True, capture_output=True,
                                 text=True)
        if "FILE SYSTEM WAS MODIFIED" in checked.stdout:
            raise AssertionError("e2fsck repaired a freshly created ext volume")
        check_disk_timestamps(repaired)
        dialogue(image, after, work / "extended-read",
                 "@prompt::mount /dev/sdb1 /mnt",
                 "@prompt::/mnt/PROBE verify", "EXT_TIME_READBACK_OK::",
                 rejects=("TIME_MISMATCH",))

        old_disk, old_part = format_on_target(image, work, False)
        old_probe = add_probe(old_disk, old_part, probe, work / "legacy-probe.img")
        dialogue(image, old_probe, work / "legacy-range",
                 "@prompt::mount /dev/sdb1 /mnt",
                 "@prompt::/mnt/PROBE legacy", "EXT_LEGACY_RANGE_OK::",
                 rejects=("LEGACY_OVERFLOW_ACCEPTED", "TIME_MISMATCH"))
    print("ext inode timestamps and target mkfs: PASS")


if __name__ == "__main__":
    main()
