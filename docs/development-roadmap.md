# 后续开发 TODO

这里只记录尚未完成的工作。已实现的格式、接口与限制见 `docs/storage/`、`docs/install/` 和 `docs/architecture/`；测试证据留在对应文档及 `tests/`。修复时每项单独说明行为变化与验证方法。

## ext 文件系统兼容性

- [ ] **完整处理 `RO_COMPAT_LARGE_FILE` 所允许的文件大小。** 当前超级块允许此位，读 inode 时却拒绝普通文件非零的 `i_dir_acl`（文件大小高 32 位）。核对 inode → VFS `stat`/`lseek`/`read`/`write`/`truncate` → ext2 块映射及回写的 64 位路径；在块号、`i_blocks` 或磁盘格式达到实际边界时明确报错，不能静默截断或把大文件读成空文件。用 Linux 创建跨 4 GiB 边界的稀疏文件测试读写、重挂和 Linux 复查。
- [ ] **收紧其余已放行但尚未完整处理的特性。** `COMPAT_EXT_ATTR` 已放行，驱动却不管理 `i_file_acl` 指向的外部属性块；删除或截断外来文件前应正确处理引用，或在无法保证安全时拒绝写挂。逐项核对 `RESIZE_INO`、`SPARSE_SUPER` 等白名单位的写入边界；不能把超级块位被接受等同于相应磁盘布局已获完整支持。
- [ ] ext2 三级间接块的 I/O 故障回滚仍缺定点注入验证；正常路径已实现。

## 日志后续

- [ ] 当前服务输出文件仅在服务重新启动前检查 256 KiB 上限；若长期运行的服务产生大量输出，需要在线限额或由日志收集器接管。内核环日志、`dmesg`、`klogd` 和挂载诊断的现有语义见 `docs/architecture/system-logging.md`。
- [ ] 将仍经 `wb_printf` 输出的重要驱动错误逐步改成带准确级别和来源的 `klogf`；遇到重复硬件错误时增加按设备限速。不要把这些诊断直接写入交互式 TTY。

## 仍待验收或后续设计

- [ ] 真机验证 USB 意外拔出后的 I/O 失败、旧 fd 与重新扫描；QEMU 的 EHCI/UHCI/xHCI 回归已完成，见 `docs/architecture/usb-removal.md`。
- [ ] 真机 UEFI 启动、FAT32 互操作和 AHCI/USB 性能基准；现有 QEMU/OVMF 结果与格式边界分别见 `docs/install/`、`docs/storage/`。
- [ ] 大量文件从旧 ext inode 格式迁移至扩展时间格式，以及真机安装验收，见 `docs/storage/ext-time-migration.md`。
- [ ] `msync`、`mprotect` 和更完整的文件映射类型；现有 `MAP_SHARED` 边界见 `docs/storage/file-page-mmap.md`。
- [ ] ext3/ext4 的日志、崩溃恢复等更大特性集，以及调度器重构，待出现明确需求或可复现的瓶颈后再定范围。
