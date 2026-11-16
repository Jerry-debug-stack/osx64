#!/usr/bin/env python3
"""Send one ASCII command to a detached screen serial session, checking echo.

The guest polls a 16-byte UART FIFO. Pushing an entire command through
`screen -X stuff` can overrun it even when the host-side write succeeds.
"""

import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import time


PROMPT = re.compile(r"(?m)^\[root[^\n]*\]\$")


def screen(session: str, *arguments: str) -> None:
    subprocess.run(["screen", "-S", session, "-p", "0", "-X", *arguments],
                   check=True, stdout=subprocess.DEVNULL)


def current_input(session: str, snapshot: Path) -> str | None:
    snapshot.unlink(missing_ok=True)
    screen(session, "hardcopy", str(snapshot))
    display = snapshot.read_text(errors="replace")
    matches = list(PROMPT.finditer(display))
    if not matches:
        return None
    # A command wrapped at the screen edge has continuation lines without
    # another prompt. They belong to the current input, before Enter.
    return display[matches[-1].end():].replace("\n", "").rstrip()


def wait_input(session: str, snapshot: Path, expected: str,
               timeout: float = 3.0) -> bool:
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        if current_input(session, snapshot) == expected:
            return True
        time.sleep(0.05)
    return False


def send_paced(session: str, command: str, chunk_size: int,
               interval: float) -> None:
    for start in range(0, len(command), chunk_size):
        screen(session, "stuff", command[start:start + chunk_size])
        time.sleep(interval)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-s", "--session", required=True)
    parser.add_argument("--chunk", type=int, default=4)
    parser.add_argument("--interval-ms", type=int, default=40)
    parser.add_argument("command", help="one printable ASCII command")
    args = parser.parse_args()
    if not args.command or len(args.command) > 512 or not args.command.isascii() or \
       any(ord(ch) < 32 or ord(ch) == 127 for ch in args.command) or \
       args.chunk < 1 or args.chunk > 8 or args.interval_ms < 10:
        parser.error("command must be 1-512 printable ASCII bytes; chunk 1-8, interval >=10 ms")

    with tempfile.TemporaryDirectory(prefix="osx64-serial-") as temporary:
        snapshot = Path(temporary) / "screen.txt"
        if not wait_input(args.session, snapshot, ""):
            print("serial_send: guest shell is not at an empty prompt")
            return 1
        for chunk, interval in ((args.chunk, args.interval_ms / 1000),
                                (1, max(args.interval_ms / 1000, 0.05))):
            send_paced(args.session, args.command, chunk, interval)
            if wait_input(args.session, snapshot, args.command):
                screen(args.session, "stuff", "\r")
                print(f"serial_send: sent {len(args.command)} verified bytes")
                return 0
            # Do not submit a partially echoed command. Clear and try slowly.
            screen(args.session, "stuff", "\x15")
            if not wait_input(args.session, snapshot, ""):
                print("serial_send: echo mismatch; input could not be cleared")
                return 1
        print("serial_send: echo mismatch; command was not executed")
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
