# UEFI/OVMF 启动实验

现有 `make all` 仍生成 Legacy BIOS/MBR 镜像。下面的独立实验用该镜像的
ext2 BOOT 分区读取同一份 `kernel.elf`，以 ext2 SYSTEM 分区作为 `/`；另建
一个临时 GPT/FAT32 EFI System Partition，只存放 `BOOTX64.EFI`。不改动原
镜像；QEMU 对它使用 qcow2 覆盖层。

宿主机需要 `qemu-system-x86_64`、KVM、OVMF 4 MiB 固件、带
`x86_64-efi` 模块的 `grub-mkimage`、`sgdisk`、`mkfs.fat`、`mmd`、
`mcopy`、`qemu-img` 和 Python 3。当前脚本使用
`/usr/share/edk2/x64/OVMF_CODE.4m.fd` 与 `OVMF_VARS.4m.fd`；其他发行版
可调整脚本中的 OVMF 路径。固件实验关闭 Secure Boot。

在仓库根目录执行 `make all`，记下输出中的 `Raw hard disk image created:`
路径。把该路径代入下面的 `<IMAGE>`：

```sh
python3 tests/uefi_boot_qemu.py \
    --image <IMAGE> \
    --out-dir /tmp/osx64-uefi-test
```

如需验证 GRUB 模块用户包，先执行 `make user-bundle`，再给脚本加
`--user-bundle target/build/<BUILD_CONFIG>/usr/pkg/boot-bundle-default.tar`。
脚本会创建 `esp.img`、EFI 文件、OVMF 变量副本、系统盘覆盖层和
`serial.log`；看到 `PASS: UEFI shell` 表示串口已出现 Shell 提示符。

EFI GRUB 使用 `multiboot2`。原 `multiboot` 能把内核送到 ACPI 初始化，
但 OVMF 的 RSDP 不在 BIOS 低内存扫描区。内核新增 Multiboot2 头和
早期适配器，读取命令行、内存图、帧缓冲、模块及 ACPI RSDP，再交给
原有初始化逻辑。AP 启动的 INIT deassert ICR 值同时从错误的 NMI
delivery mode 改为 INIT deassert；OVMF 双核及模块用户包均已进入 Shell。

这是 QEMU 下的 EFI 启动验证。它没有改变现有 BIOS 安装镜像，也没有
在真实机器安装 EFI 启动项。另一个
[EFI 文件部署测试](efi-file-deploy.md)会用 osx64 的 FAT32 驱动复制
`BOOTX64.EFI`，然后让 OVMF 从该 ESP 加载 BOOT 分区的共用 `grub.cfg`。
当前 ACPI 表查找使用 RSDT，只有 XSDT 的固件尚未适配；真机 UEFI
启动仍待验证。

协议依据：[GNU GRUB 的 Multiboot2 规范](https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html)
和 [Intel 软件开发手册的本地 APIC ICR 定义](https://cdrdv2-public.intel.com/835754/253668-sdm-vol-3a.pdf)。
