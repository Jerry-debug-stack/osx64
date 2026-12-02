# 独立测试

## ext2 三级间接块

`ext2_triple_probe.c` 是独立的 newlib 用户态探针，不进入主 Makefile。用 1 KiB
块的临时 ext2 分区，先执行 `write`、`verify`、`verify-range`，重挂后再验证；
随后分别执行 `shrink`、`cut-double`、`zero` 并重挂检查。三级间接块起点为
`(12 + 256 + 256²) * 1024` 字节，`verify-range` 一次读取跨越双重与三级边界。
停止 QEMU 后从临时磁盘提取分区，运行 `e2fsck -fn` 检查位图与 inode 计数。
这些测试已覆盖正常路径；磁盘 I/O 故障注入尚未做。

## `mmap` / `munmap`

`mmap_probe.c` 是独立的 newlib 程序，在 QEMU 的临时 ext2 分区上运行。
它检查零填充、跨页访问、局部 `munmap` 后的地址失效、原地址重新映射、
fork 后的数据隔离、子进程退出、exec 后映射记录清除，以及只读和
`PROT_NONE` 的访问限制。还检查普通文件的私有映射：稀疏区、EOF 所在页
的零填充、越过最后一页的错误、映射不改变文件偏移、关闭及截断后的快照
独立性，以及修改映射不回写文件。未接入主 Makefile。

## 串口交互验证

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
