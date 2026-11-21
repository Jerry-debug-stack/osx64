#!/usr/bin/env python3
"""Mixed multi-command shell stress with COM2 debugger capture on timeout."""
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


def wait_prompt(proc, buf: bytearray, cursor: int, deadline: float) -> int:
    while time.monotonic() < deadline:
        m = PROMPT.search(buf, cursor)
        if m:
            return m.end()
        ready, _, _ = select.select([proc.stdout], [], [], 0.1)
        if ready:
            chunk = os.read(proc.stdout.fileno(), 4096)
            if not chunk:
                return -1
            buf.extend(chunk)
    return -1


def debug_query(path: str, timeout: float = 20) -> bytes:
    data = b""
    try:
        c = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        c.settimeout(1)
        c.connect(path)
        c.sendall(b"\nhelp\ntasks\ncpus\nready\n")
        end = time.monotonic() + timeout
        idle = 0
        while time.monotonic() < end:
            try:
                chunk = c.recv(4096)
            except socket.timeout:
                idle += 1
                if idle > 3:
                    break
                continue
            if not chunk:
                break
            data += chunk
            idle = 0
        c.close()
    except OSError as exc:
        data = f"debug connect failed: {exc}\n".encode()
    return data


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--binary", type=Path,
                        default=Path(__file__).resolve().parents[2] /
                        "newlib-tests/out/fork_storm")
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--timeout", type=float, default=180)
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
    log_path = args.out_dir / "com1.log"
    dbg_path = args.out_dir / "com2.log"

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
    out = bytearray()
    steps = [
        ("mkdir /multi", None),
        ("echo alpha > /multi/a", None),
        ("echo beta > /multi/b", None),
        ("cat /multi/a | sort | wc -l", "1"),
        ("true && echo and-ok", "and-ok"),
        ("false || echo or-ok", "or-ok"),
        ("cp /multi/a /multi/c & cp /multi/b /multi/d & wait", None),
        ("cmp /multi/a /multi/c && cmp /multi/b /multi/d && echo copy-ok", "copy-ok"),
        ("fork_storm 8 0 99 &", None),
        ("sleep 1 &", None),
        ("date", None),
        ("wait", "FORKSTORM PASS"),
        ("cat /multi/a | sort | wc -l", "1"),
        ("rm /multi/a /multi/b /multi/c /multi/d", None),
        ("rmdir /multi", None),
    ]
    status = "unknown"
    try:
        with log_path.open("wb") as log:
            cursor = 0
            deadline = time.monotonic() + args.timeout
            cursor = wait_prompt(proc, out, cursor, deadline)
            log.write(out)
            if cursor < 0:
                status = "boot-timeout"
            else:
                for command, expected in steps:
                    proc.stdin.write((command + "\n").encode())
                    proc.stdin.flush()
                    step_deadline = time.monotonic() + args.timeout
                    while time.monotonic() < step_deadline:
                        if expected and expected.encode() in out[cursor:]:
                            # Still wait for the prompt below.
                            pass
                        if PROMPT.search(out, cursor):
                            # Consume through the prompt.
                            m = PROMPT.search(out, cursor)
                            cursor = m.end()
                            break
                        ready, _, _ = select.select([proc.stdout], [], [], 0.1)
                        if ready:
                            chunk = os.read(proc.stdout.fileno(), 4096)
                            if not chunk:
                                break
                            out.extend(chunk)
                            log.write(chunk)
                            log.flush()
                    else:
                        status = f"timeout: {command}"
                        break
                if status == "unknown":
                    status = "finished"
                    if b"FORKSTORM PASS" not in out:
                        status = "missing-forkstorm-pass"
        if status not in ("finished",):
            dbg = debug_query(sock)
            dbg_path.write_bytes(dbg)
            print(dbg.decode("latin1", "replace"))
        print(f"status: {status}; com1={log_path}; com2={dbg_path}")
        return 0 if status == "finished" else 1
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=3)
            except subprocess.TimeoutExpired:
                proc.kill()


if __name__ == "__main__":
    sys.exit(main())
