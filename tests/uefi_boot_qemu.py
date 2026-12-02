#!/usr/bin/env python3
"""Boot the existing BIOS disk through a separate, temporary UEFI ESP.

This is an OVMF experiment, not part of the normal image Makefile.
The BIOS disk is used through a qcow2 overlay; its BOOT ext2 partition supplies
the kernel, and its SYSTEM ext2 partition remains root.
"""

import argparse
import os
from pathlib import Path
import re
import select
import shutil
import subprocess
import time
import uuid


ESP_START = 2048 * 512
UUID_OFFSET = 1024 + 104


def run(*args):
    subprocess.run(args, check=True)


def ext2_uuid(image, offset):
    with image.open("rb") as disk:
        disk.seek(offset + 1024 + 56)
        if disk.read(2) != b"\x53\xef":
            raise ValueError("expected ext2 BOOT and SYSTEM partitions")
        disk.seek(offset + UUID_OFFSET)
        raw = disk.read(16)
    if len(raw) != 16:
        raise ValueError("disk image is too short for ext2 UUID")
    return str(uuid.UUID(bytes=raw))


def bios_partition_starts(image):
    with image.open("rb") as disk:
        mbr = disk.read(512)
    if len(mbr) != 512 or mbr[510:512] != b"\x55\xaa":
        raise ValueError("expected a BIOS/MBR disk image")
    starts = []
    for index in range(4):
        entry = mbr[446 + index * 16:462 + index * 16]
        sectors = int.from_bytes(entry[12:16], "little")
        if sectors and entry[4] == 0x83:
            starts.append(int.from_bytes(entry[8:12], "little") * 512)
    if len(starts) != 2:
        raise ValueError("expected exactly BOOT and SYSTEM ext2 partitions")
    return starts


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--timeout", type=int, default=70)
    parser.add_argument("--cpus", type=int, default=2)
    parser.add_argument("--machine", choices=("pc", "q35"), default="q35")
    parser.add_argument("--user-bundle", type=Path,
                        help="load the staged user tar as a Multiboot2 module")
    parser.add_argument("--efi-file", type=Path,
                        help="use a prebuilt BOOTX64.EFI that loads BOOT's grub.cfg")
    parser.add_argument("--esp-image", type=Path,
                        help="boot an existing GPT disk whose ESP was populated by osx64")
    args = parser.parse_args()
    if args.efi_file and args.user_bundle:
        parser.error("--efi-file and --user-bundle cannot be combined")
    if args.esp_image and (args.efi_file or args.user_bundle):
        parser.error("--esp-image cannot be combined with EFI-file or user-bundle staging")
    image = args.image.resolve()
    out = args.out_dir.resolve()
    out.mkdir(parents=True, exist_ok=True)

    boot_start, system_start = bios_partition_starts(image)
    boot_uuid = ext2_uuid(image, boot_start)
    system_uuid = ext2_uuid(image, system_start)
    early = out / "early.cfg"
    early_config = (
        "serial --unit=0 --speed=115200\n"
        "terminal_input serial\nterminal_output serial\n"
        "insmod part_msdos\ninsmod ext2\n"
        f"search --no-floppy --fs-uuid --set=root {boot_uuid}\n"
        "set prefix=($root)/grub\n"
    )
    if args.user_bundle:
        early_config += "search --no-floppy --label OSXEFI --set=esp\n"
    early_config += (f"multiboot2 /kernels/fallback/kernel.elf "
                     f"root=UUID={system_uuid} os.release=fallback" +
                     (" user=module" if args.user_bundle else "") + "\n")
    if args.user_bundle:
        early_config += "module2 ($esp)/user-update.tar osx64-user-update\n"
    efi = out / "BOOTX64.EFI"
    if args.efi_file:
        shutil.copyfile(args.efi_file.resolve(strict=True), efi)
    elif not args.esp_image:
        early.write_text(early_config + "boot\n")
        run("grub-mkimage", "-O", "x86_64-efi", "-p", "/grub",
            "-c", str(early), "-o", str(efi),
            "part_gpt", "part_msdos", "fat", "ext2", "search",
            "search_fs_uuid", "search_label", "test", "configfile", "multiboot2",
            "all_video", "serial", "normal")

    # 64 MiB GPT disk: a 62 MiB FAT32 partition begins at LBA 2048.
    esp = out / "esp.img"
    fat = out / "esp-fat.img"
    if args.esp_image:
        shutil.copyfile(args.esp_image.resolve(strict=True), esp)
    else:
        with esp.open("wb") as disk:
            disk.truncate(64 * 1024 * 1024)
        run("sgdisk", "--zap-all", "--new=1:2048:129023",
            "--typecode=1:ef00", "--change-name=1:OSX64-ESP", str(esp))
        with fat.open("wb") as partition:
            partition.truncate(62 * 1024 * 1024)
        run("mkfs.fat", "-F", "32", "-n", "OSXEFI", str(fat))
        run("mmd", "-i", str(fat), "::/EFI", "::/EFI/BOOT")
        run("mcopy", "-i", str(fat), str(efi), "::/EFI/BOOT/BOOTX64.EFI")
        if args.user_bundle:
            run("mcopy", "-i", str(fat), str(args.user_bundle.resolve()),
                "::/user-update.tar")
        with esp.open("r+b") as disk, fat.open("rb") as partition:
            disk.seek(ESP_START)
            shutil.copyfileobj(partition, disk, 1024 * 1024)

    ovmf = Path("/usr/share/edk2/x64")
    vars_copy = out / "OVMF_VARS.fd"
    shutil.copyfile(ovmf / "OVMF_VARS.4m.fd", vars_copy)
    overlay = out / "system.qcow2"
    run("qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw",
        "-b", str(image), str(overlay))
    command = [
        "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
        "-smp", str(args.cpus), "-m", "4096", "-machine", args.machine,
        "-display", "none", "-serial", "stdio", "-monitor", "none",
        "-drive", f"if=pflash,unit=0,format=raw,readonly=on,file={ovmf / 'OVMF_CODE.4m.fd'}",
        "-drive", f"if=pflash,unit=1,format=raw,file={vars_copy}",
        "-device", "ahci,id=ahci",
        "-drive", f"if=none,id=system,format=qcow2,file={overlay}",
        "-device", "ide-hd,drive=system,bus=ahci.0,bootindex=2",
        "-drive", f"if=none,id=esp,format=raw,file={esp}",
        "-device", "ide-hd,drive=esp,bus=ahci.1,bootindex=1",
    ]
    serial = out / "serial.log"
    output = bytearray()
    reached_shell = False
    process = subprocess.Popen(command, stdin=subprocess.PIPE,
                               stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                               bufsize=0)
    try:
        deadline = time.monotonic() + args.timeout
        with serial.open("wb") as log:
            while time.monotonic() < deadline and process.poll() is None:
                ready, _, _ = select.select([process.stdout], [], [], 0.2)
                if not ready:
                    continue
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    break
                output.extend(chunk)
                log.write(chunk)
                log.flush()
                if re.search(rb"\[root[^\r\n]*\]\$", output):
                    reached_shell = True
                    break
    finally:
        process.terminate()
        try:
            process.wait(timeout=5)
        except subprocess.TimeoutExpired:
            process.kill()
            process.wait()
    print(f"BOOT UUID: {boot_uuid}; SYSTEM UUID: {system_uuid}")
    print(f"{'PASS' if reached_shell else 'FAIL'}: UEFI shell; log={serial}")
    if not reached_shell:
        print(output[-2500:].decode("utf-8", errors="replace"))
        raise SystemExit(1)


if __name__ == "__main__":
    main()
