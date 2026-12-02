# ext 文件时间迁移

本项采用 **ext2 块映射 + ext4 扩展 inode 时间字段** 的受限格式。它保持当前文件数据和目录布局，不启用 extents、日志、64 位块号或元数据校验和。BOOT 分区仍可用现有 ext2；新的时间格式只要求 SYSTEM 分区使用 256 字节 inode。完整 ext4 不属于这一格式。

## 现有边界

- x86-64 newlib 的 `time_t` 是 64 位 `long`，内核原始 `stat` 的秒字段也是 `int64_t`。RAMFS 已使用 64 位时间；FAT32 有独立的 1980–2107 范围。
- ext2 的旧 inode 仅有 32 位秒字段。当前驱动把它按无符号数读写，并允许 `utimens` 设置到 `UINT32_MAX`，但标准旧 ext2 inode 的时间是**有符号** 32 位：2038 年之后的位模式会被 Linux 工具解释为 1901–1969 年。宿主 `mke2fs -I 128` 也会提示 128 字节 inode 不能处理 2038 年后的日期。
- 当前 `mkfs.ext2` 生成 128 字节 inode，没有扩展时间字段。因此只改用户 ABI 或 `time_t` 无法解决磁盘兼容性。

## 选定的磁盘子集

`s_feature_ro_compat` 增加标准 `EXTRA_ISIZE` 位；`s_inode_size` 为 256，`s_min_extra_isize` 和 `s_want_extra_isize` 至少为 32。每个已分配 inode 的 `i_extra_isize` 必须覆盖 `i_ctime_extra`、`i_mtime_extra` 和 `i_atime_extra`。扩展字段低 2 位记录 epoch，高 30 位记录纳秒。旧格式按有符号 32 位解释和限制；新格式按 [Linux ext4 inode 文档](https://www.kernel.org/doc/html/latest/filesystems/ext4/inodes.html#inode-timestamps) 编解码。

superblock 上的未知或未实现特性仍拒绝挂载。尤其不能因为采用扩展时间字段就接受 extents、日志、metadata checksum、64bit 或 flex_bg。官方 [ext4 superblock 特性表](https://www.kernel.org/doc/html/latest/filesystems/ext4/super.html) 列出了各位的语义。目录 inode 上的索引标志和普通文件的高位大小也暂不支持。

宿主可以用 `mke2fs -t ext2 -I 256 -O extra_isize` 创建这个特性组合；目标机的格式化工具需要显式的新格式选项，不能悄悄改变旧 `mkfs.ext2` 的行为。格式化后的文件系统应先由宿主 `e2fsck` 检查，再在 QEMU 中设置 2038 前后、2106 后及负时间，并重启读回。宿主 `debugfs` 的历史版本对扩展时间的输出曾有误判，验收以原始字段、内核读回和 `e2fsck` 一致性为主。

## 创建、迁移和回退

新 SYSTEM 分区先格式化为上述子集，再以文件级复制迁移旧系统，并核对内容、链接、权限和时间；不在已挂载的旧分区上原地改 inode 大小或特性位。BOOT 的内核和 GRUB 选择只在新分区验收后更新。若新盘不可用，可重新选择未改动的旧 SYSTEM；旧内核不得写挂新格式，因为它可能忽略 `EXTRA_ISIZE`。过去由 osx64 写入旧 ext2 的 2038 年后时间位模式有歧义，迁移前应报告，必要时由用户明确重新设置。

验收次序：旧磁盘范围限制与读回 → 新磁盘 inode/特性校验 → 新格式时间编解码 → 目标机格式化选项 → 文件级迁移文档与 QEMU 启动。每步独立提交。
