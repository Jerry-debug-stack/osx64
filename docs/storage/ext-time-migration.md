# ext 文件时间迁移

本项采用 **ext2 块映射 + ext4 扩展 inode 时间字段** 的受限格式。它保持当前文件数据和目录布局，不启用 extents、日志、64 位块号或元数据校验和。BOOT 分区仍可用现有 ext2；新的时间格式只要求 SYSTEM 分区使用 256 字节 inode。完整 ext4 不属于这一格式。

## 现有边界

- x86-64 newlib 的 `time_t` 是 64 位 `long`，内核原始 `stat` 的秒字段也是 `int64_t`。RAMFS 已使用 64 位时间；FAT32 有独立的 1980–2107 范围。
- ext2 的旧 inode 仅有 32 位秒字段。当前驱动把它按无符号数读写，并允许 `utimens` 设置到 `UINT32_MAX`，但标准旧 ext2 inode 的时间是**有符号** 32 位：2038 年之后的位模式会被 Linux 工具解释为 1901–1969 年。宿主 `mke2fs -I 128` 也会提示 128 字节 inode 不能处理 2038 年后的日期。
- 当前 `mkfs.ext2` 生成 128 字节 inode，没有扩展时间字段。因此只改用户 ABI 或 `time_t` 无法解决磁盘兼容性。

## 选定的磁盘子集

`s_feature_ro_compat` 增加标准 `EXTRA_ISIZE` 位；`s_inode_size` 为 256，`s_min_extra_isize` 和 `s_want_extra_isize` 至少为 32。每个已分配 inode 的 `i_extra_isize` 必须覆盖 `i_ctime_extra`、`i_mtime_extra` 和 `i_atime_extra`。扩展字段低 2 位记录 epoch，高 30 位记录纳秒。旧格式按有符号 32 位解释和限制；新格式按 [Linux ext4 inode 文档](https://www.kernel.org/doc/html/latest/filesystems/ext4/inodes.html#inode-timestamps) 编解码。

superblock 上的未知或未实现特性仍拒绝挂载。尤其不能因为采用扩展时间字段就接受 extents、日志、metadata checksum、64bit 或 flex_bg。官方 [ext4 superblock 特性表](https://www.kernel.org/doc/html/latest/filesystems/ext4/super.html) 列出了各位的语义。目录 inode 上的索引标志和普通文件的高位大小也暂不支持。

宿主 `make all` 的 SYSTEM 镜像使用 `mke2fs -t ext2 -I 256 -O extra_isize`；目标机用 `mkfs.ext2 --ext-time DEVICE` 创建新 SYSTEM，块大小仍在交互提示时选择。BOOT 仍用旧格式。旧 `mkfs.ext2 DEVICE` 的 128 字节 inode 行为不变。

`tests/ext2_extended_time_qemu.py` 在双核 KVM 中分别调用目标机两种格式化模式，以 newlib `utimensat/stat` 检查负时间、2040 年、2106 年后的时间和旧格式的范围拒绝；新格式还检查原始磁盘字段、重启后读回及宿主 `e2fsck -fn/-fy`。`e2fsck -fy` 对新建卷无需修复，并保留扩展时间字段。畸形 superblock 最小扩展长度及根 inode 扩展长度会被拒绝。宿主 `debugfs` 1.47.4 对本次 2040 年字段仍显示 2176 年，而 [Linux ext4 编解码](https://github.com/torvalds/linux/blob/master/fs/ext4/ext4.h) 和原始字段与内核读回符合签名低 32 位加 epoch 的定义；不要仅凭 `debugfs stat` 的日期判断此格式是否正确。

## 创建、迁移和回退

新 SYSTEM 分区先格式化为上述子集，再按 [安装盘安装步骤](../install/02-install-from-installer.md)以文件级复制迁移旧系统，并核对内容、链接、权限和时间；不在已挂载的旧分区上原地改 inode 大小或特性位。BOOT 的内核和 GRUB 选择只在新分区验收后更新。若新盘不可用，可重新选择未改动的旧 SYSTEM；旧内核不得写挂新格式，因为它可能忽略 `EXTRA_ISIZE`。过去由 osx64 写入旧 ext2 的 2038 年后时间位模式有歧义，迁移前应报告，必要时由用户明确重新设置。

旧格式在当前时钟超过有符号 32 位范围时拒绝挂载；目前没有旧格式只读挂载模式。新格式的普通文件访问、修改、状态变更时间范围为 1901 年至 2446 年；`dtime` 与 superblock 时间仍是原有 32 位字段，本轮不扩展这些维护字段。完整 ext4 日志、extents、校验和、64 位块号及在线 inode 格式升级仍不支持。

验收覆盖旧磁盘范围限制与读回、新磁盘 inode/特性校验、新格式时间编解码、目标机格式化选项和 QEMU 从新 SYSTEM 启动。实际旧盘向新盘的大量文件迁移仍需在安装时核对，不把上述功能测试当作迁移验收。
