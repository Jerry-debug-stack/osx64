#!/usr/bin/env python3
"""Drive an interactive serial guest through explicit expect/send steps."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import select
import subprocess
import sys
import time


# The line editor redraws an incomplete prompt after each typed character.
# A completed prompt starts on a fresh line, possibly after ANSI cursor and
# erase sequences; cursor-only redraws on the current line must not match.
PROMPT = re.compile(
    rb"(?:^|[\r\n])(?:\x1b(?:\[[0-?]*[ -/]*[@-~]|[78]))*"
    rb"\[root[^\r\n]*\]\$ ?"
)


def digest(path):
    result = hashlib.sha256()
    with path.open("rb") as source:
        for chunk in iter(lambda: source.read(1024 * 1024), b""):
            result.update(chunk)
    return result.hexdigest()


def image_format(path):
    result = subprocess.run(["qemu-img", "info", "--output=json", str(path)],
                            check=True, capture_output=True, text=True)
    fmt = json.loads(result.stdout)["format"]
    if fmt not in ("raw", "qcow2"):
        raise ValueError(f"unsupported QEMU image format: {fmt}")
    return fmt


def parse_step(value):
    expected, separator, line = value.partition("::")
    if not separator or not expected or "\n" in line:
        raise argparse.ArgumentTypeError("step must be EXPECTED::LINE")
    return expected, line


def send_verified(process, log, output, start, line, char_delay, timeout):
    """Feed the next byte only after the guest has echoed the preceding bytes."""
    encoded = line.encode()
    for length, byte in enumerate(encoded, 1):
        process.stdin.write(bytes((byte,)))
        process.stdin.flush()
        if char_delay:
            time.sleep(char_delay)
        until = time.monotonic() + timeout
        while encoded[:length] not in output[start:]:
            if time.monotonic() >= until or process.poll() is not None:
                return False
            ready, _, _ = select.select([process.stdout], [], [], 0.05)
            if ready:
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    return False
                output.extend(chunk)
                log.write(chunk)
                log.flush()
    process.stdin.write(b"\n")
    process.stdin.flush()
    return True


def send_unverified(process, log, output, line, char_delay, timeout):
    """Drain redraw output while typing so a long line cannot block QEMU."""
    for byte in (line + "\n").encode():
        until = time.monotonic() + timeout
        while True:
            if time.monotonic() >= until or process.poll() is not None:
                return False
            readable, writable, _ = select.select(
                [process.stdout], [process.stdin], [], 0.05)
            if readable:
                chunk = os.read(process.stdout.fileno(), 4096)
                if not chunk:
                    return False
                output.extend(chunk)
                log.write(chunk)
                log.flush()
            if writable:
                os.write(process.stdin.fileno(), bytes((byte,)))
                if char_delay:
                    time.sleep(char_delay)
                break
    return True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True,
                        help="raw or qcow2 boot image")
    parser.add_argument("--extra-drive", type=Path)
    parser.add_argument("--asset-drive", type=Path,
                        help="optional third drive for test scripts or inputs")
    parser.add_argument("--extra-drive-physical-block-size", type=int,
                        choices=(4096,),
                        help="advertise a 512e AHCI test disk")
    parser.add_argument("--cpus", type=int, default=5)
    parser.add_argument("--memory-mib", type=int, default=4096,
                        help="guest RAM in MiB (default: 4096)")
    parser.add_argument("--accel", choices=("tcg", "kvm"),
                        default=os.environ.get("QEMU_ACCEL", "tcg"),
                        help="QEMU accelerator (KVM needs /dev/kvm)")
    parser.add_argument("--cpu", default=os.environ.get("QEMU_CPU", "max"),
                        help="QEMU CPU model; use 'host' with KVM")
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--char-delay", type=float, default=0,
                        help="pause between serial input bytes for slow guest line editors")
    parser.add_argument("--verify-echo", action="store_true",
                        help="wait for guest echo before sending each byte")
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--keep-overlays", action="store_true",
                        help="retain disposable disks for inspecting or resuming a long build")
    parser.add_argument("--step", action="append", type=parse_step, required=True)
    parser.add_argument("--reject", action="append", default=[])
    args = parser.parse_args()
    if args.cpus < 1 or args.memory_mib < 256 or args.timeout <= 0 or args.char_delay < 0:
        parser.error("cpus and timeout must be positive, memory-mib >= 256, and char-delay nonnegative")
    if args.extra_drive_physical_block_size and not args.extra_drive:
        parser.error("--extra-drive-physical-block-size requires --extra-drive")

    image = args.image.resolve(strict=True)
    extra = args.extra_drive.resolve(strict=True) if args.extra_drive else None
    asset = args.asset_drive.resolve(strict=True) if args.asset_drive else None
    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    if any(out_dir.iterdir()):
        parser.error("output directory must be empty")
    image_hash = digest(image)
    extra_hash = digest(extra) if extra else None
    asset_hash = digest(asset) if asset else None
    image_fmt = image_format(image)
    extra_fmt = image_format(extra) if extra else None
    asset_fmt = image_format(asset) if asset else None
    boot_overlay = out_dir / "boot.qcow2"
    subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", image_fmt,
                    "-b", str(image), str(boot_overlay)], check=True)
    command = ["qemu-system-x86_64", "-accel", args.accel,
               "-cpu", args.cpu, "-smp", str(args.cpus), "-m", str(args.memory_mib),
               "-display", "none", "-serial", "stdio", "-monitor", "none",
               "-device", "ahci,id=ahci",
               "-drive", f"file={boot_overlay},if=none,id=disk0,format=qcow2",
               "-device", "ide-hd,drive=disk0,bus=ahci.0"]
    if extra:
        extra_overlay = out_dir / "extra.qcow2"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", extra_fmt,
                        "-b", str(extra), str(extra_overlay)], check=True)
        extra_device = "ide-hd,drive=disk1,bus=ahci.1"
        if args.extra_drive_physical_block_size:
            extra_device += (",physical_block_size=" +
                             str(args.extra_drive_physical_block_size))
        command.extend(["-drive", f"file={extra_overlay},if=none,id=disk1,format=qcow2",
                        "-device", extra_device])
    if asset:
        asset_overlay = out_dir / "asset.qcow2"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", asset_fmt,
                        "-b", str(asset), str(asset_overlay)], check=True)
        command.extend(["-drive", f"file={asset_overlay},if=none,id=disk2,format=qcow2",
                        "-device", "ide-hd,drive=disk2,bus=ahci.2"])

    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    output = bytearray()
    cursor = 0
    step_index = 0
    deadline = time.monotonic() + args.timeout
    status = "passed"
    try:
        with (out_dir / "serial.log").open("wb") as log:
            while step_index < len(args.step):
                if time.monotonic() >= deadline:
                    status = f"timeout at step {step_index + 1}"
                    break
                ready, _, _ = select.select([process.stdout], [], [], 0.2)
                if ready:
                    chunk = os.read(process.stdout.fileno(), 4096)
                    if not chunk:
                        status = f"QEMU exited at step {step_index + 1}"
                        break
                    output.extend(chunk)
                    log.write(chunk)
                    log.flush()
                expected, line = args.step[step_index]
                match = (PROMPT.search(output, cursor) if expected == "@prompt" else
                         re.search(re.escape(expected.encode()), output[cursor:]))
                if match:
                    cursor = (match.end() if expected == "@prompt" else cursor + match.end())
                    step_index += 1
                    if line:
                        if args.verify_echo:
                            if not send_verified(process, log, output, cursor, line,
                                                 args.char_delay, args.timeout):
                                status = f"incomplete serial echo at step {step_index}"
                                break
                        else:
                            if not send_unverified(process, log, output, line,
                                                   args.char_delay, args.timeout):
                                status = f"incomplete serial send at step {step_index}"
                                break
                    deadline = time.monotonic() + args.timeout
                if process.poll() is not None and step_index < len(args.step):
                    status = f"QEMU exited at step {step_index + 1}"
                    break
    finally:
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=3)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        process.stdin.close()
        process.stdout.close()

    if status == "passed":
        for rejected in args.reject:
            if rejected.encode() in output:
                status = f"rejected output: {rejected}"
                break
    if (digest(image) != image_hash or
            (extra and digest(extra) != extra_hash) or
            (asset and digest(asset) != asset_hash)):
        status = "original image changed"
    if status == "passed" and not args.keep_overlays:
        boot_overlay.unlink()
        if extra:
            extra_overlay.unlink()
        if asset:
            asset_overlay.unlink()
    print(f"{status}: {step_index}/{len(args.step)} steps; log={out_dir / 'serial.log'}")
    return 0 if status == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())
