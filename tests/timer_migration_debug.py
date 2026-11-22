#!/usr/bin/env python3
"""Exercise task-timer migration and source lazy re-arm via COM2 counters."""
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


def inject(image: Path, binaries: dict[str, Path], work: Path) -> Path:
    target = work / "test.img"
    system = work / "system.ext2"
    shutil.copyfile(image, target)
    subprocess.run(["dd", "if=" + str(image), "of=" + str(system),
                    "bs=1M", "skip=33", "count=478"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for name, binary in binaries.items():
        path = f"/os/bin/{name}"
        subprocess.run(["debugfs", "-w", "-R", f"rm {path}", str(system)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["debugfs", "-w", "-R",
                        f"write {binary} {path}", str(system)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        subprocess.run(["debugfs", "-w", "-R",
                        f"sif {path} mode 0100755", str(system)], check=True,
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    subprocess.run(["dd", "if=" + str(system), "of=" + str(target),
                    "bs=1M", "seek=33", "conv=notrunc"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return target


def send_line(proc, data, line):
    cursor = len(data)
    raw = (line + "\n").encode()
    for off in range(0, len(raw), 8):
        proc.stdin.write(raw[off:off + 8])
        proc.stdin.flush()
        time.sleep(0.01)
    return cursor


def wait_marker(proc, data, cursor, marker, timeout):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if data.find(marker, cursor) >= 0 and PROMPT.search(data, data.find(marker, cursor)):
            return True
        ready, _, _ = select.select([proc.stdout], [], [], 0.1)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                break
            data.extend(chunk)
    return False


def debug_query(path: str, command: bytes, timeout: float = 8) -> bytes:
    data = b""
    try:
        c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        c.settimeout(1)
        c.connect(path)
        c.sendall(command)
        end = time.monotonic() + timeout
        idle = 0
        while time.monotonic() < end:
            try:
                chunk = c.recv(65536)
            except socket.timeout:
                idle += 1
                if idle >= 3:
                    break
                continue
            if not chunk:
                break
            data += chunk
            idle = 0
        c.close()
    except OSError as exc:
        data = f"debug failed: {exc}".encode()
    return data


def counters(blob: bytes):
    text = blob.decode("latin1", "replace")
    moves = sum(int(x) for x in re.findall(r"timers_moved=(\d+)", text))
    pulls = sum(int(x) for x in re.findall(r"pulls=(\d+)", text))
    lazy = sum(int(x) for x in re.findall(r"lazy=(\d+)", text))
    return moves, pulls, lazy


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()
    base = Path(__file__).resolve().parents[2] / "newlib-tests/out"
    args.out_dir.mkdir(parents=True, exist_ok=True)
    work = args.out_dir / "work"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir()
    image = inject(args.image, {"timer_storm": base / "timer_storm",
                                "timer_lazy": base / "timer_lazy"}, work)
    sock = str(args.out_dir / "debug.sock")
    try:
        os.unlink(sock)
    except FileNotFoundError:
        pass
    qemu = [
        "qemu-system-x86_64", "-accel", "kvm", "-cpu", "host",
        "-smp", "5", "-m", "4096", "-display", "none",
        "-serial", "stdio",
        "-chardev", f"socket,id=dbg,path={sock},server=on,wait=off",
        "-serial", "chardev:dbg", "-monitor", "none",
        "-device", "ahci,id=ahci",
        "-drive", f"file={image},if=none,id=disk0,format=raw",
        "-device", "ide-hd,drive=disk0,bus=ahci.0",
    ]
    proc = subprocess.Popen(qemu, stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, bufsize=0)
    data = bytearray()
    log = (args.out_dir / "com1.log").open("wb")
    try:
        end = time.monotonic() + args.timeout
        while time.monotonic() < end and not PROMPT.search(data):
            ready, _, _ = select.select([proc.stdout], [], [], 0.1)
            if ready:
                data.extend(os.read(proc.stdout.fileno(), 4096))
        if not PROMPT.search(data):
            print("boot-timeout")
            return 1
        cursor = send_line(proc, data, "timer_storm 32 8 200000")
        if not wait_marker(proc, data, cursor, b"TIMERSTORM PASS", args.timeout):
            print("timer-storm-timeout")
            return 1
        after = debug_query(sock, b"\ncpus\n")
        moves, pulls, lazy0 = counters(after)
        print(f"migration counters: timers_moved={moves} pulls={pulls}")
        cursor = send_line(proc, data, "timer_lazy")
        if not wait_marker(proc, data, cursor, b"TIMERLAZY PASS", args.timeout):
            print("timer-lazy-timeout")
            return 1
        time.sleep(0.2)
        after = debug_query(sock, b"\ncpus\n")
        moves2, pulls2, lazy = counters(after)
        print(f"lazy counters: lazy={lazy} timers_moved={moves2}")
        ok = moves > 0 and lazy > 0
        print("TIMER MIGRATION/LAZY PASS" if ok else
              "TIMER MIGRATION/LAZY FAIL")
        log.write(data)
        return 0 if ok else 1
    finally:
        log.close()
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
