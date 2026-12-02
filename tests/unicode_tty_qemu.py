#!/usr/bin/env python3
"""Exercise canonical erase, osh editing/history, and vi over a serial PTY."""
from pathlib import Path
import os
import select
import socket
import subprocess
import tempfile
import time


ROOT = Path(__file__).resolve().parents[1]


def wait_for(sock, data, marker, timeout=30):
    end = time.monotonic() + timeout
    while marker not in data:
        if time.monotonic() >= end:
            raise AssertionError(f"missing {marker!r}; tail={data[-400:]!r}")
        ready, _, _ = select.select([sock], [], [], 0.1)
        if ready:
            chunk = sock.recv(65536)
            if not chunk:
                raise AssertionError("serial disconnected")
            data.extend(chunk)


def main():
    subprocess.run(["make", "-s", "all"], cwd=ROOT, check=True)
    key = subprocess.check_output(
        ["make", "-s", "--eval=show-key:;@echo $(BUILD_CONFIG)",
         "show-key"], cwd=ROOT, text=True).strip()
    image = ROOT / "target/images" / key / "default/hdd.img"
    with tempfile.TemporaryDirectory(prefix="osx64-unicode-tty-") as temp:
        work = Path(temp)
        overlay = work / "boot.qcow2"
        serial = work / "serial.sock"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2",
                        "-F", "raw", "-b", str(image), str(overlay)],
                       check=True)
        process = subprocess.Popen([
            "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
            "-smp", "5", "-m", "4096", "-display", "none",
            "-serial", f"unix:{serial},server=on,wait=off",
            "-monitor", "none", "-device", "ahci,id=ahci",
            "-drive", f"file={overlay},if=none,id=disk0,format=qcow2",
            "-device", "ide-hd,drive=disk0,bus=ahci.0"],
            stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        sock = None
        try:
            deadline = time.monotonic() + 20
            while sock is None:
                try:
                    sock = socket.socket(socket.AF_UNIX)
                    sock.connect(str(serial))
                except OSError:
                    if sock:
                        sock.close()
                    sock = None
                    if time.monotonic() >= deadline:
                        raise AssertionError("serial socket unavailable")
                    time.sleep(0.05)
            data = bytearray()
            prompt = b"[root  /]$"
            wait_for(sock, data, prompt)

            data.clear()
            sock.sendall(b"cat\r")
            time.sleep(0.2)
            data.clear()
            sock.sendall("中".encode() + b"\x7f" + "文".encode() + b"\r")
            wait_for(sock, data, b"\r\r\n" + "文".encode() + b"\r\r\n")
            data.clear()
            sock.sendall(b"\x04")
            wait_for(sock, data, prompt)

            data.clear()
            sock.sendall("echo 中文X".encode())
            time.sleep(0.2)
            sock.sendall(b"\x1b[D\x7f\r")
            wait_for(sock, data, b"\r\r\n" + "中X".encode() + b"\r\r\n")
            data.clear()
            sock.sendall(b"\x1b[A\r")
            wait_for(sock, data, b"\r\r\n" + "中X".encode() + b"\r\r\n")
            wait_for(sock, data, prompt)

            data.clear()
            sock.sendall(b"vi /tmp/unicode-vi\r")
            wait_for(sock, data, b"-- NORMAL --")
            data.clear()
            sock.sendall("i中文abc".encode())
            time.sleep(0.2)
            sock.sendall(b"\x1b")
            time.sleep(0.2)
            sock.sendall(b":wq\r")
            wait_for(sock, data, prompt, 40)
            data.clear()
            sock.sendall(b"cat /tmp/unicode-vi\r")
            wait_for(sock, data, "中文abc".encode())
            print("Unicode PTY, osh, vi: PASS")
        finally:
            if sock:
                sock.close()
            process.terminate()
            process.wait(timeout=3)


if __name__ == "__main__":
    main()
