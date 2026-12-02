#!/usr/bin/env python3
"""Drive an interactive serial guest through explicit expect/send steps."""

import argparse
import hashlib
import os
from pathlib import Path
import re
import select
import socket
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


def parse_step(value):
    expected, separator, line = value.partition("::")
    if not separator or not expected:
        raise argparse.ArgumentTypeError("step must be EXPECTED::LINE")
    return expected, line


def has_complete_line(output, marker):
    return re.search(rb"(?:^|[\r\n])" + re.escape(marker.encode()) +
                     rb"(?=[\r\n])", output) is not None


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


def hmp_command(monitor_path, command):
    with socket.socket(socket.AF_UNIX) as monitor:
        monitor.settimeout(3)
        monitor.connect(str(monitor_path))
        monitor.recv(4096)  # Initial prompt.
        monitor.sendall(command.encode() + b"\n")
        response = bytearray()
        deadline = time.monotonic() + 3
        while b"\r\n(qemu) " not in response:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                raise TimeoutError(f"QEMU monitor did not finish {command}")
            ready, _, _ = select.select([monitor], [], [], remaining)
            if ready:
                chunk = monitor.recv(8192)
                if not chunk:
                    raise RuntimeError("QEMU monitor disconnected")
                response.extend(chunk)
        return bytes(response)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True,
                        help="raw boot image built by make")
    parser.add_argument("--blkdebug-config", type=Path,
                        help="inject boot-drive I/O errors using QEMU blkdebug rules")
    parser.add_argument("--trace-events", type=Path,
                        help="enable QEMU trace events; save trace.log in --out-dir")
    parser.add_argument("--extra-drive", type=Path)
    parser.add_argument("--extra-blkdebug-config", type=Path,
                        help="inject extra AHCI-drive I/O errors using QEMU blkdebug rules")
    parser.add_argument("--usb-drive", type=Path,
                        help="attach a writable USB mass-storage disk")
    parser.add_argument("--usb-blkdebug-config", type=Path,
                        help="inject USB-drive I/O errors using QEMU blkdebug rules")
    parser.add_argument("--usb-controller", choices=("xhci", "ehci", "uhci"),
                        default="xhci", help="controller for --usb-drive")
    parser.add_argument("--usb-remove-on",
                        help="remove the USB device through QEMU monitor when this guest text appears")
    parser.add_argument("--usb-reinsert-on",
                        help="reinsert the removed USB drive when this guest text appears")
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
    parser.add_argument("--burst", action="store_true",
                        help="send each step's whole input at once; LINE may contain newlines")
    parser.add_argument("--burst-bps", type=int, default=0,
                        help="pace --burst input in 16-byte chunks at this serial bit rate")
    parser.add_argument("--out-dir", required=True, type=Path)
    parser.add_argument("--keep-overlays", action="store_true",
                        help="retain disposable disks for inspecting or resuming a long build")
    parser.add_argument("--step", action="append", type=parse_step, required=True)
    parser.add_argument("--reject", action="append", default=[])
    args = parser.parse_args()
    if args.cpus < 1 or args.memory_mib < 256 or args.timeout <= 0 or args.char_delay < 0 or args.burst_bps < 0:
        parser.error("cpus and timeout must be positive, memory-mib >= 256, and char-delay nonnegative")
    if args.burst_bps and not args.burst:
        parser.error("--burst-bps requires --burst")
    if args.extra_drive_physical_block_size and not args.extra_drive:
        parser.error("--extra-drive-physical-block-size requires --extra-drive")
    if args.extra_blkdebug_config and not args.extra_drive:
        parser.error("--extra-blkdebug-config requires --extra-drive")
    if args.usb_remove_on and not args.usb_drive:
        parser.error("--usb-remove-on requires --usb-drive")
    if args.usb_reinsert_on and not args.usb_remove_on:
        parser.error("--usb-reinsert-on requires --usb-remove-on")
    if args.usb_blkdebug_config and not args.usb_drive:
        parser.error("--usb-blkdebug-config requires --usb-drive")
    if args.usb_blkdebug_config and args.usb_reinsert_on:
        parser.error("USB blkdebug and monitor reinsertion cannot be combined")

    image = args.image.resolve(strict=True)
    blkdebug = args.blkdebug_config.resolve(strict=True) if args.blkdebug_config else None
    trace_events = args.trace_events.resolve(strict=True) if args.trace_events else None
    extra = args.extra_drive.resolve(strict=True) if args.extra_drive else None
    extra_blkdebug = (args.extra_blkdebug_config.resolve(strict=True)
                      if args.extra_blkdebug_config else None)
    usb = args.usb_drive.resolve(strict=True) if args.usb_drive else None
    usb_blkdebug = (args.usb_blkdebug_config.resolve(strict=True)
                    if args.usb_blkdebug_config else None)
    out_dir = args.out_dir.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    if any(out_dir.iterdir()):
        parser.error("output directory must be empty")
    image_hash = digest(image)
    extra_hash = digest(extra) if extra else None
    usb_hash = digest(usb) if usb else None
    boot_overlay = out_dir / ("boot.raw" if blkdebug else "boot.qcow2")
    monitor_path = out_dir / "monitor.sock"
    if blkdebug:
        # blkdebug's sector filter applies to its child. Wrap a raw copy so
        # the filter sees guest LBAs rather than qcow2 metadata offsets.
        subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                        str(image), str(boot_overlay)], check=True)
    else:
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw",
                        "-b", str(image), str(boot_overlay)], check=True)
    boot_file = f"blkdebug:{blkdebug}:{boot_overlay}" if blkdebug else str(boot_overlay)
    boot_format = "raw" if blkdebug else "qcow2"
    boot_drive = f"file={boot_file},if=none,id=disk0,format={boot_format}"
    if blkdebug:
        boot_drive += ",werror=report"
    command = ["qemu-system-x86_64", "-accel", args.accel,
               "-cpu", args.cpu, "-smp", str(args.cpus), "-m", str(args.memory_mib),
               "-display", "none", "-serial", "stdio", "-monitor",
               f"unix:{monitor_path},server=on,wait=off" if args.usb_remove_on else "none",
               "-device", "ahci,id=ahci",
               "-drive", boot_drive,
               "-device", "ide-hd,drive=disk0,bus=ahci.0"]
    if trace_events:
        command.extend(["-trace", f"events={trace_events},file={out_dir / 'trace.log'}"])
    if extra:
        extra_overlay = out_dir / ("extra.raw" if extra_blkdebug else "extra.qcow2")
        if extra_blkdebug:
            subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                            str(extra), str(extra_overlay)], check=True)
        else:
            subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw",
                            "-b", str(extra), str(extra_overlay)], check=True)
        extra_device = "ide-hd,drive=disk1,bus=ahci.1"
        if args.extra_drive_physical_block_size:
            extra_device += (",physical_block_size=" +
                             str(args.extra_drive_physical_block_size))
        extra_file = (f"blkdebug:{extra_blkdebug}:{extra_overlay}"
                      if extra_blkdebug else str(extra_overlay))
        extra_format = "raw" if extra_blkdebug else "qcow2"
        command.extend(["-drive", f"file={extra_file},if=none,id=disk1,format={extra_format}" +
                        (",werror=report" if extra_blkdebug else ""),
                        "-device", extra_device])
    if usb:
        usb_overlay = out_dir / ("usb.raw" if usb_blkdebug else "usb.qcow2")
        if usb_blkdebug:
            subprocess.run(["cp", "--reflink=auto", "--sparse=always",
                            str(usb), str(usb_overlay)], check=True)
        else:
            subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2", "-F", "raw",
                            "-b", str(usb), str(usb_overlay)], check=True)
        usb_file = (f"blkdebug:{usb_blkdebug}:{usb_overlay}"
                    if usb_blkdebug else str(usb_overlay))
        usb_format = "raw" if usb_blkdebug else "qcow2"
        controller = {"xhci": "qemu-xhci", "ehci": "usb-ehci",
                      "uhci": "piix3-usb-uhci"}[args.usb_controller]
        bus = args.usb_controller + ".0"
        command.extend(["-device", f"{controller},id={args.usb_controller}",
                        "-drive", f"file={usb_file},if=none,id=usb0,format={usb_format}",
                        "-device", f"usb-storage,id=usbdev,drive=usb0,bus={bus}"])

    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    output = bytearray()
    cursor = 0
    step_index = 0
    deadline = time.monotonic() + args.timeout
    status = "passed"
    usb_removed = False
    usb_reinserted = False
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
                    for rejected in args.reject:
                        match_at = output.find(rejected.encode())
                        if (match_at >= 0 and
                                (b"\n" in output[match_at:] or
                                 b"\r" in output[match_at:])):
                            status = f"rejected output: {rejected}"
                            break
                    if status != "passed":
                        break
                    if (args.usb_remove_on and not usb_removed and
                            has_complete_line(output, args.usb_remove_on)):
                        response = hmp_command(monitor_path, "device_del usbdev")
                        if b"Error:" in response or b"unknown" in response:
                            status = f"USB removal failed: {response!r}"
                            break
                        usb_removed = True
                    if (args.usb_reinsert_on and usb_removed and
                            not usb_reinserted and
                            has_complete_line(output, args.usb_reinsert_on)):
                        response = hmp_command(
                            monitor_path,
                            f"drive_add 0 file={usb_overlay},if=none,"
                            "id=usb1,format=qcow2")
                        if b"Error:" in response or b"unknown" in response:
                            status = f"USB drive re-add failed: {response!r}"
                            break
                        response = hmp_command(
                            monitor_path,
                            f"device_add usb-storage,id=usbdev2,drive=usb1,bus={bus}")
                        if b"Error:" in response or b"unknown" in response:
                            status = f"USB reinsertion failed: {response!r}"
                            break
                        usb_reinserted = True
                expected, line = args.step[step_index]
                if expected == "@prompt":
                    match = PROMPT.search(output, cursor)
                elif expected.startswith("@line:"):
                    match = re.search(rb"(?:^|[\r\n])" +
                                      re.escape(expected[6:].encode()) +
                                      rb"(?=[\r\n])", output[cursor:])
                else:
                    match = re.search(re.escape(expected.encode()), output[cursor:])
                if match:
                    cursor = (match.end() if expected == "@prompt" else cursor + match.end())
                    step_index += 1
                    if line:
                        if args.burst:
                            payload = (line + "\n").encode()
                            step = 16 if args.burst_bps else len(payload)
                            for pos in range(0, len(payload), step):
                                part = payload[pos:pos + step]
                                process.stdin.write(part)
                                process.stdin.flush()
                                if args.burst_bps:
                                    time.sleep(len(part) * 10 / args.burst_bps)
                        elif args.verify_echo:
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
    if status == "passed" and args.usb_remove_on and not usb_removed:
        status = "USB removal marker was not observed"
    if status == "passed" and args.usb_reinsert_on and not usb_reinserted:
        status = "USB reinsertion marker was not observed"
    if (digest(image) != image_hash or
            (extra and digest(extra) != extra_hash) or
            (usb and digest(usb) != usb_hash)):
        status = "original image changed"
    if status == "passed" and not args.keep_overlays:
        boot_overlay.unlink()
        if extra:
            extra_overlay.unlink()
        if usb:
            usb_overlay.unlink()
    print(f"{status}: {step_index}/{len(args.step)} steps; log={out_dir / 'serial.log'}")
    return 0 if status == "passed" else 1


if __name__ == "__main__":
    sys.exit(main())
