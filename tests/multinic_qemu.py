#!/usr/bin/env python3
"""Exercise two independent QEMU user networks and the single-NIC fallback.

Build the image first. This script only writes qcow2 overlays and fixtures in
--out-dir; it never changes the raw image or the project's Makefile.
"""

import argparse
from functools import partial
from http.server import SimpleHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import os
import re
import select
import socket
import subprocess
import threading
import time


PROMPT = re.compile(
    rb"(?:^|[\r\n])(?:\x1b(?:\[[0-?]*[ -/]*[@-~]|[78]))*"
    rb"\[root[^\r\n]*\]\$ ?"
)


class QuietHandler(SimpleHTTPRequestHandler):
    def log_message(self, *_args):
        pass


class Guest:
    def __init__(self, image, directory, networks, port, target_port=22):
        directory.mkdir(parents=True)
        overlay = directory / "disk.qcow2"
        subprocess.run(["qemu-img", "create", "-q", "-f", "qcow2",
                        "-F", "raw", "-b", str(image), str(overlay)],
                       check=True)
        self.monitor_path = directory / "monitor.sock"
        cmd = ["qemu-system-x86_64", "-enable-kvm", "-cpu", "host",
               "-smp", "2", "-m", "2048", "-display", "none",
               "-serial", "stdio", "-monitor",
               f"unix:{self.monitor_path},server=on,wait=off",
               "-device", "ahci,id=ahci", "-drive",
               f"file={overlay},if=none,id=disk0,format=qcow2",
               "-device", "ide-hd,drive=disk0,bus=ahci.0"]
        for index in range(networks):
            options = (f"user,id=n{index},net=10.17.{index + 1}.0/24,"
                       f"tftp={directory.parent / ('tftp' + str(index))}")
            if index == 0 and port:
                options += f",hostfwd=tcp:127.0.0.1:{port}-:{target_port}"
            cmd += ["-netdev", options, "-device",
                    f"e1000e,netdev=n{index},mac=52:54:00:11:11:0{index + 1}"]
        self.process = subprocess.Popen(cmd, stdin=subprocess.PIPE,
                                        stdout=subprocess.PIPE,
                                        stderr=subprocess.STDOUT, bufsize=0)
        self.log = (directory / "serial.log").open("wb")
        self.output = bytearray()
        self.cursor = 0
        try:
            self.wait_prompt(45)
        except Exception:
            self.close()
            raise

    def read(self, timeout):
        ready, _, _ = select.select([self.process.stdout], [], [], timeout)
        if ready:
            chunk = os.read(self.process.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("QEMU exited")
            self.output.extend(chunk)
            self.log.write(chunk)
            self.log.flush()
        elif self.process.poll() is not None:
            raise RuntimeError("QEMU exited")

    def wait_prompt(self, timeout=25):
        until = time.monotonic() + timeout
        while time.monotonic() < until:
            match = PROMPT.search(self.output, self.cursor)
            if match:
                end = match.end()
                result = bytes(self.output[self.cursor:end])
                self.cursor = end
                return result.decode("utf-8", "replace")
            self.read(min(0.2, max(0, until - time.monotonic())))
        raise TimeoutError("guest prompt timeout")

    def command(self, line, *expected, timeout=25):
        self.process.stdin.write((line + "\n").encode())
        self.process.stdin.flush()
        output = self.wait_prompt(timeout)
        for text in expected:
            if text not in output:
                raise AssertionError(f"{line!r}: missing {text!r}; got {output!r}")
        return output

    def until_command(self, line, expected, attempts=40):
        for _ in range(attempts):
            output = self.command(line)
            if expected in output:
                return output
            time.sleep(0.5)
        raise AssertionError(f"{line!r}: never observed {expected!r}")

    def set_link(self, device, up):
        deadline = time.monotonic() + 5
        while not self.monitor_path.exists() and time.monotonic() < deadline:
            time.sleep(0.05)
        with socket.socket(socket.AF_UNIX) as monitor:
            monitor.connect(str(self.monitor_path))
            monitor.settimeout(2)
            monitor.recv(4096)
            monitor.sendall(f"set_link {device} {'on' if up else 'off'}\n".encode())
            response = monitor.recv(4096)
            if b"Error" in response or b"unknown" in response:
                raise RuntimeError(f"QEMU monitor: {response!r}")

    def close(self):
        self.process.terminate()
        try:
            self.process.wait(timeout=3)
        except subprocess.TimeoutExpired:
            self.process.kill()
            self.process.wait()
        self.log.close()
        self.process.stdin.close()
        self.process.stdout.close()


def free_port():
    with socket.socket() as sock:
        sock.bind(("127.0.0.1", 0))
        return sock.getsockname()[1]


def run(image, out_dir):
    out_dir.mkdir(parents=True, exist_ok=True)
    for index in range(2):
        directory = out_dir / f"tftp{index}"
        directory.mkdir()
        (directory / f"nic{index}.txt").write_text(f"udp-nic{index}-ok\n")
    http_dir = out_dir / "http"
    http_dir.mkdir()
    (http_dir / "probe.txt").write_text("osx64-multinic-tcp-ok\n")
    server = ThreadingHTTPServer(("127.0.0.1", 0),
        partial(QuietHandler, directory=str(http_dir)))
    threading.Thread(target=server.serve_forever, daemon=True).start()
    http_port = server.server_address[1]
    try:
        guest = Guest(image, out_dir / "dual", 2, 0)
        try:
            guest.until_command("netctl show", "10.17.1.15")
            guest.until_command("netctl show", "10.17.2.15")
            guest.command("cat /run/network/resolver", "10.17.1.3")
            guest.command("netctl route get 10.17.2.2", "dev eth1")
            guest.command("netctl route get 1.1.1.1", "dev eth0")
            for index in range(2):
                guest.command(
                    f"tftp get 10.17.{index + 1}.2 nic{index}.txt /root/nic{index}.txt",
                    "received")
                guest.command(f"cat /root/nic{index}.txt", f"udp-nic{index}-ok")
                guest.command(
                    f"httpget 10.17.{index + 1}.2 /probe.txt {http_port}",
                    "osx64-multinic-tcp-ok")
            guest.command("netctl addr add eth1 10.17.2.30/24")
            guest.command("netctl route get 10.17.2.2 from 10.17.2.30",
                          "src 10.17.2.30")
            guest.command(
                "tftp get 10.17.2.2 nic1.txt /root/nic1-bound.txt 69 10.17.2.30",
                "received")
            guest.command(
                f"httpget 10.17.2.2 /probe.txt {http_port} 10.17.2.2 10.17.2.30",
                "osx64-multinic-tcp-ok")
            guest.command("netctl route add 8.8.8.0/24 via 10.17.2.2 dev eth1 metric 5")
            guest.command("netctl route get 8.8.8.8", "dev eth1", "metric 5")
            guest.command("netctl dhcp eth1 off")
            guest.command("netctl show", "10.17.1.15", "10.17.2.30")
            guest.command("netctl dhcp eth1 on")
            guest.until_command("netctl show", "10.17.2.15")
            guest.set_link("n0", False)
            guest.until_command("netctl route get 1.1.1.1", "dev eth1")
            guest.until_command("cat /run/network/resolver", "10.17.2.3")
            guest.command(f"httpget 10.17.2.2 /probe.txt {http_port}",
                          "osx64-multinic-tcp-ok")
            guest.set_link("n0", True)
            guest.until_command("netctl show", "10.17.1.15")
            guest.until_command("cat /run/network/resolver", "10.17.1.3")
            mac_file = "/etc/network/interfaces/52-54-00-11-11-02.conf"
            guest.command(f"echo Mode=static > {mac_file}")
            guest.command(f"echo Address=10.17.2.40/24 >> {mac_file}")
            guest.command(f"echo Gateway=10.17.2.2 >> {mac_file}")
            guest.command("svc restart system:netmanager", "restart requested")
            guest.until_command("netctl show", "10.17.2.40")
            guest.until_command("netctl show", "10.17.1.15")
        finally:
            guest.close()

        ssh_port = free_port()
        guest = Guest(image, out_dir / "single", 1, ssh_port)
        try:
            guest.until_command("netctl show", "10.17.1.15")
            guest.command("resolve example.com", "example.com:")
            guest.command(f"httpget 10.17.1.2 /probe.txt {http_port}",
                          "osx64-multinic-tcp-ok")
            guest.command("ssh-keygen", "host key")
            guest.command("svc restart system:sshd", "restart requested")
            deadline = time.monotonic() + 10
            while True:
                try:
                    with socket.create_connection(("127.0.0.1", ssh_port), 1) as sock:
                        banner = sock.recv(128)
                    if banner.startswith(b"SSH-2.0-"):
                        break
                except OSError:
                    pass
                if time.monotonic() >= deadline:
                    raise AssertionError("single-NIC SSH banner unavailable")
                time.sleep(0.25)
        finally:
            guest.close()
    finally:
        server.shutdown()
        server.server_close()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--image", required=True, type=Path)
    parser.add_argument("--out-dir", required=True, type=Path)
    args = parser.parse_args()
    run(args.image.resolve(strict=True), args.out_dir.resolve())
    print(f"multi-NIC QEMU checks passed; logs: {args.out_dir}")
