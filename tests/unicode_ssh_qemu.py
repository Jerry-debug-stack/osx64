#!/usr/bin/env python3
"""Verify UTF-8 command output through an authenticated QEMU SSH session."""

from pathlib import Path
import subprocess
import sys
import tempfile

from multinic_qemu import Guest, free_port


ROOT = Path(__file__).resolve().parents[1]


def main():
    subprocess.run(["make", "-s", "all"], cwd=ROOT, check=True)
    key = subprocess.check_output(
        ["make", "-s", "--eval=show-key:;@echo $(BUILD_CONFIG)",
         "show-key"], cwd=ROOT, text=True).strip()
    image = ROOT / "target/images" / key / "default/hdd.img"
    with tempfile.TemporaryDirectory(prefix="osx64-unicode-ssh-") as temp:
        work = Path(temp)
        identity = work / "id_ed25519"
        subprocess.run(["ssh-keygen", "-q", "-t", "ed25519", "-N", "",
                        "-f", str(identity)], check=True)
        public = (work / "id_ed25519.pub").read_text().strip()
        port = free_port()
        guest = Guest(image, work / "guest", 1, port)
        try:
            guest.until_command("netctl show", "10.17.1.15")
            guest.command("ssh-keygen", "host key")
            guest.command("mkdir -p /etc/ssh")
            guest.command(f"echo {public} > /etc/ssh/authorized_keys")
            guest.command("svc restart system:sshd", "restart requested")
            result = subprocess.run([
                "ssh", "-o", "StrictHostKeyChecking=no",
                "-o", "UserKnownHostsFile=/dev/null",
                "-o", "IdentitiesOnly=yes", "-o", "ConnectTimeout=10",
                "-i", str(identity), "-p", str(port), "root@127.0.0.1",
                "echo ASCII 中文"], text=True, capture_output=True, timeout=20)
            if result.returncode != 0 or result.stdout != "ASCII 中文\n":
                raise AssertionError((result.returncode, result.stdout,
                                      result.stderr))
        finally:
            guest.close()
    print("SSH UTF-8 text: PASS")


if __name__ == "__main__":
    main()
