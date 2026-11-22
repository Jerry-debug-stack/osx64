#!/usr/bin/env python3
"""Boot with a COM2 debug socket and exercise the reserved debug core."""
import argparse
import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from pathlib import Path



def _run(args):
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)


def prepare_debug_image(image):
    """Copy the image and add debug.core=4 to its BOOT grub.cfg."""
    work = Path(tempfile.mkdtemp(prefix="osx64-debug-smoke-"))
    boot = work / "boot.ext2"
    prepared = work / "image.img"
    cfg = work / "grub.cfg"
    shutil.copyfile(image, prepared)
    # BOOT is the first 32 MiB partition at the 1 MiB boundary.
    _run(["dd", f"if={prepared}", f"of={boot}",
          "bs=1M", "skip=1", "count=32", "status=none"])
    _run(["debugfs", "-R", f"dump /grub/grub.cfg {cfg}", str(boot)])
    text = cfg.read_text()
    found = False
    lines = []
    for line in text.splitlines(keepends=True):
        if "multiboot" in line and "/kernel.elf" in line:
            found = True
            if re.search(r"debug\.core=\S+", line):
                line = re.sub(r"debug\.core=\S+", "debug.core=4", line)
            else:
                line = line.rstrip("\r\n") + " debug.core=4\n"
        lines.append(line)
    if not found:
        shutil.rmtree(work, ignore_errors=True)
        raise RuntimeError("no multiboot kernel line in BOOT grub.cfg")
    cfg.write_text("".join(lines))
    _run(["debugfs", "-w", "-R", "rm /grub/grub.cfg", str(boot)])
    _run(["debugfs", "-w", "-R", f"write {cfg} /grub/grub.cfg", str(boot)])
    _run(["debugfs", "-w", "-R", "sif /grub/grub.cfg mode 0100644",
          str(boot)])
    _run(["dd", f"if={boot}", f"of={prepared}",
          "bs=1M", "seek=1", "count=32", "conv=notrunc", "status=none"])
    return prepared, work

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--socket", default="/tmp/osx64-debug-smoke.sock")
    args = parser.parse_args()

    if not args.image.is_file():
        parser.error("image not found")
    try:
        os.unlink(args.socket)
    except FileNotFoundError:
        pass

    prepared, work = prepare_debug_image(args.image)
    qemu = [
        "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
        "-smp", "5", "-m", "4096", "-display", "none",
        "-serial", "null",
        "-chardev", f"socket,id=dbg,path={args.socket},server=on,wait=off",
        "-serial", "chardev:dbg", "-monitor", "none",
        "-device", "ahci,id=ahci",
        "-drive", f"file={prepared},if=none,id=disk0,format=raw",
        "-device", "ide-hd,drive=disk0,bus=ahci.0",
    ]
    process = subprocess.Popen(qemu, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
    client = None
    try:
        deadline = time.monotonic() + args.timeout
        while time.monotonic() < deadline and not os.path.exists(args.socket):
            time.sleep(0.05)
        if not os.path.exists(args.socket):
            print("FAIL: debug socket not created")
            return 1
        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        client.settimeout(2)
        client.connect(args.socket)
        time.sleep(1.0)
        client.sendall(b"\nhelp\ncpus\npool\n")
        data = b""
        end = time.monotonic() + args.timeout
        while time.monotonic() < end:
            try:
                chunk = client.recv(4096)
            except socket.timeout:
                continue
            if not chunk:
                break
            data += chunk
            if b"[dbg] cpu=4 debug=1" in data and b"used=" in data:
                break
        text = data.decode("latin1", "replace")
        print(text)
        ok = "[dbg] core 4 debugger ready" in text
        ok = ok and "[dbg] cpu=4 debug=1" in text
        ok = ok and "used=" in text
        print("DEBUG CORE SMOKE PASS" if ok else "DEBUG CORE SMOKE FAIL")
        return 0 if ok else 1
    finally:
        if client is not None:
            client.close()
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()
        shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
