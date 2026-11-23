#!/usr/bin/env python3
"""Build a disposable image and run the socket/poll guest smoke program."""

from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import argparse
import shutil
import socket
import subprocess
import tempfile
import threading

from multinic_qemu import Guest, free_port


ROOT = Path(__file__).resolve().parents[1]
NEWLIB = ROOT.parent / "newlib/x86_64-elf-c99-osx64"


class QuietHandler(SimpleHTTPRequestHandler):
    def log_message(self, *_args):
        pass


def run_command(*command):
    subprocess.run(command, cwd=ROOT, check=True)


def build_program(directory, key):
    gcc_include = subprocess.check_output(
        ["gcc", "-print-file-name=include"], text=True).strip()
    libgcc = subprocess.check_output(
        ["gcc", "-print-libgcc-file-name"], text=True).strip()
    obj = directory / "socket_poll_smoke.o"
    binary = directory / "socket_poll_smoke"
    base = ROOT / "target/build" / key / "usr/obj"
    run_command("gcc", "-O2", "-o", str(obj), "-nostdinc",
                "-isystem", str(NEWLIB / "include"), "-isystem", gcc_include,
                "-D__osx64__", "-Iusr/newlib/include", "-m64", "-ffreestanding",
                "-nostdlib", "-fno-builtin", "-fno-stack-protector",
                "-mcmodel=large", "-mno-avx", "-mmmx", "-msse",
                "-mstackrealign", "-Iusr/include", "-c", "-g",
                "tests/socket_poll_smoke.c")
    # gcc defaults to a.out without -o when invoking this test script from
    # another directory; keep the object in the disposable test directory.
    run_command("ld", "-m", "elf_x86_64", "--entry=_user_start",
                "-o", str(binary), str(base / "newlib/crt0.o"),
                str(base / "newlib/syscalls.o"), str(obj),
                str(base / "pub/sysapi.o"), str(NEWLIB / "lib/libm.a"),
                str(NEWLIB / "lib/libc.a"), libgcc)
    return binary


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out-dir", type=Path)
    args = parser.parse_args()
    manager = tempfile.TemporaryDirectory(prefix="osx64-socket-poll-") if not args.out_dir else None
    directory = args.out_dir or Path(manager.name)
    directory.mkdir(parents=True, exist_ok=True)
    try:
        run_command("make", "-j8", "all")
        key = subprocess.check_output(
            ["make", "-s", "--eval=show-key:;@echo $(BUILD_CONFIG)",
             "show-key"], cwd=ROOT, text=True).strip()
        program = build_program(directory, key)
        stage = ROOT / "target/stage" / key / "default/image-layout"
        layout = directory / "layout"
        shutil.copytree(stage, layout)
        destination = layout / "system/os/fallback/bin/socket_poll_smoke"
        destination.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(program, destination)
        image = directory / "socket-poll.img"
        run_command("bash", "./makeiso.sh", str(layout / "boot"),
                    str(layout / "system"), str(image))

        http_root = directory / "http"
        http_root.mkdir()
        (http_root / "probe.txt").write_text("socket-poll-ok\n")
        http = ThreadingHTTPServer(("127.0.0.1", 0),
            partial(QuietHandler, directory=str(http_root)))
        threading.Thread(target=http.serve_forever, daemon=True).start()
        udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        udp.bind(("127.0.0.1", 0))

        def echo():
            udp.settimeout(30)
            try:
                data, address = udp.recvfrom(2048)
                udp.sendto(data, address)
            finally:
                udp.close()

        threading.Thread(target=echo, daemon=True).start()
        (directory / "tftp0").mkdir()
        forwarded = free_port()
        guest = Guest(image, directory / "qemu", 1, forwarded,
                      target_port=18080)
        try:
            guest.until_command("netctl show", "10.17.1.15")
            reply = []

            def inbound():
                import time
                deadline = time.monotonic() + 40
                while time.monotonic() < deadline:
                    try:
                        with socket.create_connection(
                                ("127.0.0.1", forwarded), timeout=2) as conn:
                            conn.sendall(b"ping")
                            data = conn.recv(4)
                            if data == b"pong":
                                reply.append(data)
                                return
                    except (OSError, TimeoutError):
                        pass
                    time.sleep(0.2)

            worker = threading.Thread(target=inbound, daemon=True)
            worker.start()
            guest.command(
                f"/run/os/bin/socket_poll_smoke {http.server_port} {udp.getsockname()[1]}",
                "SOCKET_POLL_PASS", timeout=50)
            worker.join(timeout=2)
            if reply != [b"pong"]:
                raise AssertionError("accepted socket did not echo via read/write")
        finally:
            guest.close()
            http.shutdown()
        print("socket and mixed-fd poll: PASS")
    finally:
        if manager:
            manager.cleanup()


if __name__ == "__main__":
    main()
