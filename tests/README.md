# 串口交互验证

先运行 `make`，再把生成的 `target/images/<配置>/default/hdd.img` 传给脚本。脚本使用临时 qcow2 覆盖层，不改动原始镜像。

```sh
python3 tests/qemu_serial_dialogue.py \
  --image path/to/hdd.img \
  --out-dir "$(mktemp -d)" \
  --step '@prompt::whoami' \
  --step 'root::'
```

每个 `--step` 是 `预期串口文本::随后输入的命令`；`@prompt` 匹配 shell 提示符。


## TTY smoke

`tty_serial_smoke.py` boots a disposable image, sends canonical CR and
backspace through the serial PTY, checks that `cat` returns to the shell, and
checks that shell input preserves a byte >= 0x80.


`keymap_test.sh` is a host-side unit test for the local key encoder
(control characters, arrows, Home/End/Delete, function keys, and Alt).

## Multi-NIC IPv4

`multinic_qemu.py` needs KVM (`/dev/kvm`) because the kernel requires a
TSC-deadline timer. It boots disposable qcow2 overlays with two independent
e1000e user networks, then a single-NIC regression guest. It checks DHCP,
TFTP, HTTP, source binding, routes, link failover, MAC-specific persistent
configuration, DNS, and the SSH banner. Logs and overlays remain in the
chosen output directory.

Some command sandboxes hide `/dev/kvm` even when host KVM works. If a sandboxed
check cannot see the device, retry the QEMU test with host device access before
concluding that KVM is unavailable. Do not substitute TCG for this test.

```sh
python3 tests/multinic_qemu.py \
  --image target/images/<配置>/default/hdd.img \
  --out-dir "$(mktemp -d)"
```
