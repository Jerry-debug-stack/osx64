# 独立测试

## Unicode 迁移

`python3 tests/unicode_qemu.py` 构建临时镜像，在 QEMU KVM 中检查 newlib
多字节函数、UTF-8 名称的创建/改名/符号链接、重启后读取、255 字节名称及
`EILSEQ`/`ENAMETOOLONG`。脚本还会仅在临时镜像中破坏一个 ext2
目录项，确认 `getdents` 报 `EILSEQ`。它不接入主 Makefile。
`python3 tests/unicode_tty_qemu.py` 用串口 PTY 检查规范模式删字、`osh`
的中文光标/历史、`vi` 的中文输入与保存。
`python3 tests/unicode_ssh_qemu.py` 在临时镜像中生成一次性密钥，
通过 QEMU 本地转发验证 SSH 命令返回中英文混排，不依赖外部 DNS。

在给现有机器部署严格校验的内核前，可运行
`sh tests/build_unicode_preflight.sh` 构建只读扫描工具，将产物传到旧系统，
执行 `unicode_preflight /persist /boot`。工具按十六进制报告非法目录项；
输出 `clean` 后再部署。新内核已拒绝读取非法名称，因此应在旧内核上扫描。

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

`sh tests/mmap_shared_qemu.sh` 在两 CPU 的临时 QEMU/KVM 镜像中编译并运行
`mmap_shared_probe.c`。它检查 ext2 `MAP_SHARED` 与普通读写互见、别名映射、
`fork`、局部解除映射、`fsync` 与重启持久化、`ftruncate/truncate/O_TRUNC`
之后的 EOF 和 `SIGBUS`、关闭后取消链接，以及另一进程持续写入时的同步。
测试脚本也不接入主 Makefile。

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

## FAT32 只读挂载

`python3 tests/fat32_read_qemu.py --image target/images/<配置>/default/hdd.img`
生成 MBR/GPT 临时盘及三种损坏输入，检查只读挂载、目录和文件读取。不接入主 Makefile。

`python3 tests/mkfs_fat32_qemu.py --image target/images/<配置>/default/hdd.img`
在 osx64 中格式化临时分区，并用宿主 `fsck.fat`、`mtools` 检查读回镜像。

`python3 tests/fat32_inplace_qemu.py --image target/images/<配置>/default/hdd.img`
覆盖已有 FAT32 文件、同步并卸载后，由宿主检查文件内容和卷结构。
