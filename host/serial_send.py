#!/usr/bin/env python3
"""Send one ASCII command to a detached screen serial session, checking echo.

The guest polls a 16-byte UART FIFO. Pushing an entire command through
`screen -X stuff` can overrun it even when the host-side write succeeds.
Only the completed command's rendered output is printed, never the UART log.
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


def hardcopy(session: str, snapshot: Path, history: bool = False) -> str:
    snapshot.unlink(missing_ok=True)
    screen(session, "hardcopy", *(("-h",) if history else ()), str(snapshot))
    # screen -X returns before its detached session writes the hardcopy.
    for _ in range(20):
        try:
            return snapshot.read_text(errors="replace")
        except FileNotFoundError:
            time.sleep(0.01)
    raise RuntimeError("screen did not write its hardcopy")


def current_input(session: str, snapshot: Path) -> str | None:
    display = hardcopy(session, snapshot)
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


def completed_output(history: str, command: str) -> str | None:
    prompts = list(PROMPT.finditer(history))
    if len(prompts) < 2 or history[prompts[-1].end():].strip():
        return None
    # Output may itself contain prompt-looking text. Find the nearest earlier
    # prompt that actually has our verified command immediately after it.
    for prompt in reversed(prompts[:-1]):
        body = history[prompt.end():prompts[-1].start()]
        position = 0
        matched = 0
        while matched < len(command) and position < len(body):
            if body[position] == "\n":  # screen wraps long input lines
                position += 1
                continue
            if body[position] != command[matched]:
                break
            position += 1
            matched += 1
        if matched == len(command):
            return body[position:].lstrip("\n").rstrip("\n")
    return None


def wait_output(session: str, snapshot: Path, command: str,
                timeout: float) -> str | None:
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        result = completed_output(hardcopy(session, snapshot, history=True),
                                  command)
        if result is not None:
            return result
        time.sleep(0.1)
    return None


def print_output(output: str, max_lines: int) -> None:
    if not output:
        print("serial_send: completed (no output)")
        return
    lines = output.splitlines()
    if len(lines) > max_lines:
        print(f"[omitted {len(lines) - max_lines} earlier output lines]")
        lines = lines[-max_lines:]
    rendered = "\n".join(lines)
    if len(rendered) > 8192:
        print(f"[omitted {len(rendered) - 8192} earlier output characters]")
        rendered = rendered[-8192:]
    print(rendered)


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-s", "--session", required=True)
    parser.add_argument("--chunk", type=int, default=4)
    parser.add_argument("--interval-ms", type=int, default=40)
    parser.add_argument("--timeout", type=float, default=10.0,
                        help="seconds to wait for the next shell prompt")
    parser.add_argument("--echo-timeout", type=float, default=3.0,
                        help="seconds to wait for all input bytes to echo")
    parser.add_argument("--max-lines", type=int, default=40,
                        help="maximum completed output lines to show")
    parser.add_argument("--no-wait", action="store_true",
                        help="send without waiting for output (e.g. reboot)")
    parser.add_argument("command", help="one printable ASCII command")
    args = parser.parse_args()
    if not args.command or len(args.command) > 512 or not args.command.isascii() or \
       any(ord(ch) < 32 or ord(ch) == 127 for ch in args.command) or \
       args.chunk < 1 or args.chunk > 8 or args.interval_ms < 10 or \
       args.timeout <= 0 or args.echo_timeout <= 0 or args.max_lines < 1:
        parser.error("command must be 1-512 printable ASCII bytes; chunk 1-8, interval >=10 ms")

    with tempfile.TemporaryDirectory(prefix="osx64-serial-") as temporary:
        snapshot = Path(temporary) / "screen.txt"
        if not wait_input(args.session, snapshot, ""):
            print("serial_send: guest shell is not at an empty prompt")
            return 1
        for chunk, interval in ((args.chunk, args.interval_ms / 1000),
                                (1, max(args.interval_ms / 1000, 0.05))):
            send_paced(args.session, args.command, chunk, interval)
            if wait_input(args.session, snapshot, args.command,
                          timeout=args.echo_timeout):
                screen(args.session, "stuff", "\r")
                if args.no_wait:
                    print(f"serial_send: submitted {len(args.command)} verified bytes")
                    return 0
                output = wait_output(args.session, snapshot, args.command,
                                     args.timeout)
                if output is None:
                    print(f"serial_send: submitted; no shell prompt within {args.timeout:g}s")
                    return 1
                print_output(output, args.max_lines)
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
