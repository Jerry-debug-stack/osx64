#!/usr/bin/env python3
"""No-wait fork/reparent stress: parent exits, init must reap the children."""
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
    subprocess.run(["debugfs", "-w", "-R", "rm /os/bin/orphan_storm",
                    str(system)], stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["debugfs", "-w", "-R",
                    f"write {binary} /os/bin/orphan_storm", str(system)],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["debugfs", "-w", "-R",
                    "sif /os/bin/orphan_storm mode 0100755", str(system)],
                   check=True, stdout=subprocess.DEVNULL,
                   stderr=subprocess.DEVNULL)
    subprocess.run(["dd", "if=" + str(system), "of=" + str(target),
                    "bs=1M", "seek=33", "conv=notrunc"], check=True,
                   stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    return target


def wait_pattern(data, cursor, pattern, deadline):
    rx = re.compile(pattern)
    while time.monotonic() < deadline:
        m = rx.search(data, cursor)
        if m:
            return m.end()
        time.sleep(0.02)
    return -1


def send_and_wait(proc, data, command, expect, timeout):
    # Start watching only after this command is queued.
    cursor = len(data)
    # The guest serial FIFO is small; chunk long shell lines.
    raw = (command + "\n").encode()
    for off in range(0, len(raw), 8):
        proc.stdin.write(raw[off:off + 8])
        proc.stdin.flush()
        time.sleep(0.01)
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        ready, _, _ = select.select([proc.stdout], [], [], 0.1)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                return False
            data.extend(chunk)
        marker = data.find(expect.encode(), cursor) if expect else cursor
        if marker < 0:
            continue
        if PROMPT.search(data, marker):
            return True
    return False


def debug_query(path: str, timeout: float = 8) -> bytes:
    out = b""
    try:
        c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        c.settimeout(1)
        c.connect(path)
        c.sendall(b"\ntasks\n")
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
            out += chunk
            idle = 0
        c.close()
    except OSError as exc:
        out = f"debug connect failed: {exc}\n".encode()
    return out


def task_stats(blob: bytes):
    text = blob.decode("latin1", "replace")
    m = re.search(r"tasks=(\d+)", text)
    if not m:
        return None, None
    count = int(m.group(1))
    zombies = len(re.findall(r"^\s+\d+\s+\d+\s+\d+\s+ZOMBIE\b", text, re.M))
    return count, zombies


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--binary", type=Path,
                        default=Path(__file__).resolve().parents[2] /
                        "newlib-tests/out/orphan_storm")
    parser.add_argument("--children", type=int, default=128)
    parser.add_argument("--waves", type=int, default=10)
    parser.add_argument("--delay-us", type=int, default=10000)
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=120)
    args = parser.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    work = args.out_dir / "work"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir()
    image = prepare_image(args.image, args.binary, work)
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
    status = "unknown"
    try:
        end = time.monotonic() + args.timeout
        prompt = -1
        while time.monotonic() < end:
            m = PROMPT.search(data)
            if m:
                prompt = m.end()
                break
            ready, _, _ = select.select([proc.stdout], [], [], 0.1)
            if ready:
                chunk = os.read(proc.stdout.fileno(), 4096)
                if not chunk:
                    break
                data.extend(chunk)
        if prompt < 0:
            status = "boot-timeout"
        else:
            cmd = (f"orphan_storm {args.children} {args.waves} "
                   f"{args.delay_us}; echo ORPHAN_ALL_DONE")
            if not send_and_wait(proc, data, cmd,
                                 "ORPHAN_ALL_DONE", args.timeout):
                status = "wave-timeout"
            if status == "unknown":
                # Allow init to reap the orphaned children.
                if not send_and_wait(proc, data, "sleep 2; echo ORPHAN_SYNC",
                                     "ORPHAN_SYNC", args.timeout):
                    status = "sleep-timeout"
                else:
                    first = debug_query(sock)
                    time.sleep(1.0)
                    second = debug_query(sock)
                    (args.out_dir / "com2.log").write_bytes(first + b"\n---\n" + second)
                    c1, z1 = task_stats(first)
                    c2, z2 = task_stats(second)
                    print(f"orphan tasks: {c1}/{z1} then {c2}/{z2}")
                    if c1 is None or c2 is None:
                        status = "debug-no-parser"
                    elif z1 or z2:
                        status = "zombie-leak"
                    elif c2 > c1 + 8:
                        status = "task-leak"
                    else:
                        status = "finished"
        log.write(data)
        print(f"status: {status}; com1={args.out_dir / 'com1.log'}")
        return 0 if status == "finished" else 1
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
