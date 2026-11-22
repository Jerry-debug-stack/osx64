#!/usr/bin/env python3
"""Serial TTY smoke test: CR, canonical erase, and byte-transparent shell input."""
import argparse
import os
import select
import socket
import subprocess
import sys
import time
from pathlib import Path


def wait_for(sock, data, marker, timeout, count=1):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if data.count(marker) >= count:
            return True
        r, _, _ = select.select([sock], [], [], 0.1)
        if not r:
            continue
        chunk = sock.recv(65536)
        if not chunk:
            return False
        data.extend(chunk)
    return data.count(marker) >= count


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=20)
    parser.add_argument("--socket", default="/tmp/osx64-tty-smoke.sock")
    args = parser.parse_args()
    if not args.image.is_file():
        parser.error("image not found")
    try:
        os.unlink(args.socket)
    except FileNotFoundError:
        pass

    command = [
        "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
        "-smp", "5", "-m", "4096", "-display", "none", "-monitor", "none",
        "-serial", f"unix:{args.socket},server=on,wait=off",
        "-device", "ahci,id=ahci",
        "-drive", f"file={args.image},if=none,id=disk0,format=raw",
        "-device", "ide-hd,drive=disk0,bus=ahci.0",
    ]
    process = subprocess.Popen(command, stdout=subprocess.DEVNULL,
                               stderr=subprocess.DEVNULL)
    sock = None
    data = bytearray()
    try:
        for _ in range(100):
            try:
                sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                sock.connect(args.socket)
                break
            except OSError:
                sock = None
                time.sleep(0.1)
        if sock is None:
            raise RuntimeError("serial socket not created")
        sock.setblocking(False)
        prompt = b"\x1b7[root  /]$"
        if not wait_for(sock, data, prompt, args.timeout):
            raise RuntimeError("shell prompt not reached")

        # A terminal sends CR for Enter.  Canonical cat must accept it.
        prompt_count = data.count(prompt)
        sock.sendall(b"cat\r")
        time.sleep(0.3)
        sock.sendall(b"ab\x7fc\r")
        time.sleep(0.5)
        sock.sendall(b"\x04")
        if not wait_for(sock, data, prompt, args.timeout, prompt_count + 1):
            raise RuntimeError("cat did not return to the shell")
        text = data.decode("latin1", "replace")
        if "ac" not in text:
            raise RuntimeError("canonical backspace/CR result missing")
        if b"\r\n" not in data:
            raise RuntimeError("OPOST/ONLCR output missing")

        # Canonical VWERASE and VKILL are line-discipline operations.
        prompt_count = data.count(prompt)
        sock.sendall(b"cat\r")
        time.sleep(0.2)
        sock.sendall(b"one two\x17\r")
        time.sleep(0.2)
        sock.sendall(b"junk\x15ok\r")
        time.sleep(0.4)
        sock.sendall(b"\x04")
        if not wait_for(sock, data, prompt, args.timeout, prompt_count + 1):
            raise RuntimeError("cat did not return after erase tests")
        text = data.decode("latin1", "replace")
        if "one " not in text or "ok" not in text:
            raise RuntimeError("canonical VWERASE/VKILL result missing")

        # VQUIT sends SIGQUIT to the foreground process group.
        prompt_count = data.count(prompt)
        sock.sendall(b"sleep 5\r")
        time.sleep(0.3)
        sock.sendall(b"\x1c")
        if not wait_for(sock, data, prompt, args.timeout, prompt_count + 1):
            raise RuntimeError("VQUIT did not interrupt sleep")

        # Shell readline must preserve non-ASCII bytes instead of dropping them.
        prompt_count = data.count(prompt)
        high = b"echo \xc3\xa9\r"
        sock.sendall(high)
        if not wait_for(sock, data, prompt, args.timeout, prompt_count + 1):
            raise RuntimeError("shell did not return after UTF-8 echo")
        if b"\xc3\xa9" not in data:
            raise RuntimeError("shell dropped byte >= 0x80")

        # A command that prints without a newline must not be overwritten when
        # the next line is typed; the prompt starts mid-line after HELLO WORLD.
        prompt_count = data.count(prompt)
        sock.sendall(b'printf "Hello world" | tr a-z A-Z\r')
        if not wait_for(sock, data, b"HELLO WORLD", args.timeout):
            raise RuntimeError("printf output missing before line editing")
        sock.sendall(b"abc\r")
        if not wait_for(sock, data, prompt, args.timeout, prompt_count + 1):
            raise RuntimeError("shell did not return after no-newline command")
        text = data.decode("latin1", "replace")
        start = text.rfind("HELLO WORLD")
        tail = text[start:] if start >= 0 else ""
        if "\x1b7[root" not in tail:
            raise RuntimeError("prompt missing after no-newline command")
        if "\r\x1b[2K\r" in tail:
            raise RuntimeError("readline redrew over the no-newline output")

        print("TTY SERIAL SMOKE PASS")
        return 0
    finally:
        if sock is not None:
            sock.close()
        process.terminate()
        try:
            process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            process.kill()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:
        print(f"TTY SERIAL SMOKE FAIL: {exc}", file=sys.stderr)
        sys.exit(1)
