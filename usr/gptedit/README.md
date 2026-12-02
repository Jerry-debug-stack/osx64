# GPT 分区编辑

`gptedit` 在整盘设备或普通磁盘镜像上操作 GPT。块设备按字节读写，
逻辑扇区支持 512 B 和 4 KiB。它不负责格式化文件系统或安装引导器。

```sh
gptedit /dev/sdb init
gptedit /dev/sdb add 2048 67583 linux
gptedit /dev/sdb add 67584 98303 linux
gptedit /dev/sdb boot 1 1
gptedit /dev/sdb print
gptedit /dev/sdb delete 2
```

`init` 会替换整块盘的分区表。`add` 的两个数字是**包含端点**的 LBA，
不是起点和长度；不写类型时默认 `linux`。`esp` 类型可创建，并可用
`mkfs.fat32` 格式化后挂载。`boot` 修改 GPT 的 legacy BIOS bootable
属性；内核仅把它作为同盘 BOOT 分区的候选条件，并继续验证
`osx64-boot.marker`。

工具先写备份表及备份头并同步，再写主表及主头并同步；`init` 最后
写保护性 MBR。已有磁盘的 GPT 修改保留未认识的分区类型和条目内容。
写完后尝试重新扫描；若分区已打开或挂载，重新扫描会失败，此时必须
先解除占用或重启，再使用新分区布局。中途写入或同步失败时，不继续
写下一份表；用 `print` 和内核扫描日志检查仍有效的副本。

当前 BIOS 安装文档与 GRUB core 使用 MBR 的 `part_msdos` 模块。GPT
盘的数据分区可由内核访问，但仅运行 `gptedit` 不会让 GPT 盘可启动；
GPT 上的 UEFI 启动还需要 EFI 文件、FAT32 ESP、ext2 BOOT 和 SYSTEM，
步骤见 [EFI 文件部署](../../docs/install/efi-file-deploy.md)。GPT 上的
Legacy BIOS 启动需要另行配置 GRUB 的 GPT 模块及 BIOS Boot Partition。
