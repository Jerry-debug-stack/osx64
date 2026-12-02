# FAT32 只读阶段

第一阶段的 FAT32 通过 MBR 类型 `0x0b`、`0x0c` 或 GPT EFI System 类型分区挂载。挂载时验证 FAT32 BPB、分区范围、FAT 容量和根簇；不会因分区类型匹配就跳过文件系统检查。文件、目录、长文件名读取均走现有 VFS 和块缓存。该阶段不修改 FAT 元数据。后续定长覆盖写见 [FAT32 写入进度](fat32-write.md)。

目录迭代按簇链前进，并在打开的目录 fd 中保存位置。检测超出卷范围、保留/坏簇、短链和循环链；损坏的长目录项序号或短名校验和会报格式错误。VFAT UTF-16LE 名称解码成 UTF-8，支持合法代理项组合；UTF-8 名称超过 VFS 的 255 字节上限会报名称过长。短名按 Windows 的主名/扩展名小写标志位显示。

边界：短名中的非 ASCII 字符依赖卷的 OEM 代码页；尚未引入代码页选择，因此无长名可用时会报编码错误。查找目前对 ASCII 字母不区分大小写，对非 ASCII 名称按 UTF-8 字节精确匹配。扇区大小必须与块设备报告的逻辑扇区相同。FAT32 不作为根文件系统；创建、扩展、删除、重命名和 Windows 大小写折叠留待后续阶段。

独立 QEMU 回归（不接入主 Makefile，宿主需要 `mkfs.fat`、`mtools`、`sgdisk`、`qemu-img` 与 QEMU/KVM）：

```sh
python3 tests/fat32_read_qemu.py --image target/images/<构建配置>/default/hdd.img
```

脚本生成临时 MBR/GPT FAT32 镜像，并验证只读操作、中文名称、多簇读取，以及损坏的簇链、长名校验和和 BPB 被拒绝。
