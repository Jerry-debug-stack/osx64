# 在目标机写入 UEFI 启动文件

这一步用于已有 GPT 分区表、FAT32 EFI System Partition（ESP）、ext2 BOOT
和 ext2 SYSTEM 的盘。内核仍从 BOOT 读取，SYSTEM 仍作为 `/`；ESP 只需
`/EFI/BOOT/BOOTX64.EFI`。先按 [磁盘布局](disk-layout.md)确定分区，
并用 [FAT32 格式化器](../storage/fat32-format.md)格式化 ESP。
目前不安装 UEFI NVRAM 启动项；从固件的 UEFI 磁盘或可移动设备项选择
这块盘。Secure Boot 需要关闭。

先在目标机查询**目标 BOOT 分区**的 UUID，例如：

```sh
uuid_read /dev/sdb2
```

下面的生成步骤在 Linux 开发机仓库根目录执行。把查询所得 UUID 代入，
并保证开发机有带 `x86_64-efi` 模块的 `grub-mkimage`：

```sh
make efi-boot-file BOOT_UUID=<目标_BOOT_UUID>
```

产物路径由命令输出，默认是 `target/build/<BUILD_CONFIG>/grub/BOOTX64.EFI`；
也可传 `EFI_OUTPUT=<路径>`。文件内嵌该 BOOT UUID，先按 UUID 找到 ext2
BOOT，再载入 `/grub/grub.cfg`。因此每次更换 BOOT 分区 UUID 都要重新生成。
BOOT 的 `grub.cfg` 必须来自当前代码，并将其中的 `root=UUID=` 改为目标
SYSTEM UUID；它在 BIOS 下调用 `multiboot`，在 UEFI 下调用 `multiboot2`。

把生成的 `BOOTX64.EFI` 传到目标机或放入安装介质。确认 ESP 的设备名后，
在目标机运行（示例假定 ESP 为 `/dev/sdb1`，文件暂存于 `/tmp`）：

```sh
mkfs.fat32 -n OSXEFI /dev/sdb1
mkdir /mnt/esp
mount /dev/sdb1 /mnt/esp
mkdir /mnt/esp/EFI
mkdir /mnt/esp/EFI/BOOT
cp /tmp/BOOTX64.EFI /mnt/esp/EFI/BOOT/BOOTX64.EFI
sync
umount /mnt/esp
```

`mkfs.fat32` 会清空 ESP；已有其他 EFI 文件需要保留时，跳过格式化步骤。
复制时可用现有 TFTP 或另一只 U 盘将文件先放到目标机，不要求在目标机
编译 GRUB。更新内核或用户包只需改 BOOT/SYSTEM，BOOT UUID 不变时无需
重建 EFI 文件。

独立 QEMU 验证会让 osx64 自己复制 EFI 文件到 GPT/FAT32 ESP，再由 OVMF
从该 ESP 启动，不接入主 Makefile：

```sh
python3 tests/efi_file_deploy_qemu.py --image target/images/<构建配置>/default/hdd.img
```
