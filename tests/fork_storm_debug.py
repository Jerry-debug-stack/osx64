#!/usr/bin/env python3
"""Run the exponential fork test and query the CPU4 COM2 debugger on timeout."""
import argparse
import os
import re
import select
import shutil
import socket
import subprocess
import sys
import time
from pathlib import Path

PROMPT = re.compile(rb"(?:^|\n)\[root[^\r\n]*\]\$ ")


def prepare_image(image: Path, binary: Path, work: Path) -> Path:
    target = work / "test.img"
    system = work / "system.ext2"
    shutil.copyfile(image, target)
    subprocess.run(["dd", "if=" + str(image), "of=" + str(system),
                    "bs=1M", "skip=33", "count=478"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["debugfs", "-w", "-R", "rm /os/bin/fork_storm",
                    str(system)], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["debugfs", "-w", "-R",
                    f"write {binary} /os/bin/fork_storm", str(system)],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["debugfs", "-w", "-R",
                    "sif /os/bin/fork_storm mode 0100755", str(system)],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["dd", "if=" + str(system), "of=" + str(target),
                    "bs=1M", "seek=33", "conv=notrunc"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return target


def read_until(proc, buffer: bytearray, cursor: int, pattern: bytes,
               deadline: float) -> int:
    rx = re.compile(re.escape(pattern))
    while time.monotonic() < deadline:
        match = rx.search(buffer, cursor)
        if match:
            return match.end()
        ready, _, _ = select.select([proc.stdout], [], [], 0.1)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                break
            buffer.extend(chunk)
    return -1


def debug_query(sock_path: str, timeout: float = 20) -> bytes:
    data = b""
    try:
        client = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        client.settimeout(1)
        client.connect(sock_path)
        client.sendall(b"\nhelp\ntasks\ncpus\nready\n")
        time.sleep(1.0)
        client.sendall(b"tasks\ncpus\nready\ntimers\npool\n")
        end = time.monotonic() + timeout
        idle = 0
        while time.monotonic() < end:
            try:
                chunk = client.recv(4096)
            except socket.timeout:
                idle += 1
                if idle >= 3:
                    break
                continue
            if not chunk:
                break
            data += chunk
            idle = 0
        client.close()
    except OSError as exc:
        data = f"debug connect failed: {exc}\n".encode()
    return data


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--binary", type=Path,
                        default=Path(__file__).resolve().parents[2] /
                        "newlib-tests/out/fork_storm")
    parser.add_argument("--depth", type=int, default=7)
    parser.add_argument("--delay-us", type=int, default=0)
    parser.add_argument("--boot-timeout", type=float, default=90)
    parser.add_argument("--run-timeout", type=float, default=90)
    parser.add_argument("--out-dir", type=Path, required=True)
    args = parser.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    work = args.out_dir / "work"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir()
    image = prepare_image(args.image, args.binary, work)
    sock_path = str(args.out_dir / "debug.sock")
    try:
        os.unlink(sock_path)
    except FileNotFoundError:
        pass
    serial_log = args.out_dir / "com1.log"
    debug_log = args.out_dir / "com2.log"

    qemu = [
        "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
        "-smp", "5", "-m", "4096", "-display", "none",
        "-serial", "stdio",
        "-chardev", f"socket,id=dbg,path={sock_path},server=on,wait=off",
        "-serial", "chardev:dbg", "-monitor", "none",
        "-device", "ahci,id=ahci",
        "-drive", f"file={image},if=none,id=disk0,format=raw",
        "-device", "ide-hd,drive=disk0,bus=ahci.0",
    ]
    proc = subprocess.Popen(qemu, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, bufsize=0)
    out = bytearray()
    status = "unknown"
    try:
        with serial_log.open("wb") as log:
            cursor = read_until(proc, out, 0, b"\x1b7[root  /]$",
                                time.monotonic() + args.boot_timeout)
            log.write(out)
            if cursor < 0:
                status = "boot-timeout"
            else:
                cmd = (f"fork_storm {args.depth} {args.delay_us} 99\n").encode()
                proc.stdin.write(cmd)
                proc.stdin.flush()
                deadline = time.monotonic() + args.run_timeout
                while time.monotonic() < deadline:
                    ready, _, _ = select.select([proc.stdout], [], [], 0.1)
                    if ready:
                        chunk = os.read(proc.stdout.fileno(), 4096)
                        if not chunk:
                            break
                        out.extend(chunk)
                        log.write(chunk)
                        log.flush()
                    if b"FORKSTORM PASS" in out or b"FORKSTORM FAIL" in out:
                        status = "finished"
                        break
                if status != "finished":
                    status = "run-timeout"
        if status != "finished":
            dbg = debug_query(sock_path)
            debug_log.write_bytes(dbg)
            print(dbg.decode("latin1", "replace"))
        print(f"status: {status}; com1={serial_log}; com2={debug_log}")
        return 0 if status == "finished" and b"FORKSTORM PASS" in out else 1
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
