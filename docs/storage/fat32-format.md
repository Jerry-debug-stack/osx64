# FAT32 分区格式化

`gptedit` 可建立 GPT EFI System 分区；MBR 分区仍由 `mbedit` 建立。分区重新扫描并确认设备名后，运行：

```sh
mkfs.fat32 -n OSXESP /dev/sdb1
mount /dev/sdb1 /mnt
ls /mnt
umount /mnt
```

`mkfs.fat32` 会清空指定分区。请先用 `lsblk` 确认设备名；目前块设备名形如 `sdX1`，工具拒绝名称不以分区编号结尾的块设备。已挂载分区的原始写入会被块层拒绝。也可格式化一个已预先分配大小的普通文件，用于制盘实验。

格式化器从块设备取得 512 或 4096 字节逻辑扇区大小，选择不超过 32 KiB 的簇，写入双 FAT、根目录、FSInfo、备份与主引导扇区。主引导扇区最后写入；失败时返回错误。卷太小、总扇区超出 FAT32 BPB 的 32 位范围，或无法得到合法簇数时拒绝格式化。它不创建分区表，也不安装 EFI GRUB 文件。

独立测试：

```sh
python3 tests/mkfs_fat32_qemu.py --image target/images/<构建配置>/default/hdd.img
```

测试在 osx64 中格式化临时分区，再由宿主 `fsck.fat` 与 `mtools` 检查读回镜像；不接入主 Makefile。宿主需要 QEMU/KVM、`qemu-img`、`fsck.fat` 和 `mtools`。
