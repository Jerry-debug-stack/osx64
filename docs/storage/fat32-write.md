# FAT32 写入进度

普通文件可新建、覆盖、从当前 EOF 追加、通过 `truncate/ftruncate` 扩大或截短、删除、重命名；目录可新建、列举、在为空时删除及跨目录移动。创建时直接可用的全大写 8.3 名称写短目录项；其余有效 UTF-8 名称转成 UTF-16LE 的 VFAT 长目录项，并分配唯一的 `OSxxxxxx` 短名。新目录先分配簇并写好 `.`、`..`，再发布父目录项。移动目录时更新 `..`；重命名将活动 inode 的盘上短目录项位置同步改到新位置。扩大时先将新增可见字节清零，再发布新大小；截短先发布新大小，再释放多余簇，避免文件继续指向已释放的簇。FAT 及 FSInfo 的主副本随簇变动更新。删除先撤销短目录项的可见性，仍打开的文件可继续访问；最后一个引用关闭后才回收簇，同一目录槽位重新使用时也不会错误复用旧 inode。目录创建、查找、列举与文件读写共用卷锁；不同大小写拼法指向同一个活动 inode。`fsync` 与 `O_SYNC` 刷新所在盘的块缓存和设备缓存，`sync` 仍由全局同步路径处理。QEMU 写入后由宿主 `fsck.fat` 和 `mtools` 读回验证。

创建时写 FAT 创建、访问与修改时间；普通写入和截断更新时间，`touch`、`utimensat`、`futimens` 可设置访问与修改时间，`stat/fstat` 从目录项返回这些值。FAT 时间按 UTC 解读，修改时间精度为 2 秒，访问时间只有日期；合法范围为 1980 至 2107 年，超出范围的显式设置报错。FAT 创建时间放在 `ctime`，与 POSIX 的 inode 状态变化时间含义不同。

尚未支持：从文件末尾以外的位置直接稀疏写入；需要先 `truncate` 扩大文件，才能从原 EOF 后的位置写入。名称比较使用 Unicode 18.0 简单大写映射，不做多字符大小写展开或 Unicode 规范化；新增名称不会与这一映射下的现有名称或短别名冲突。短目录项若只含未配置 OEM 代码页的非 ASCII 字节，读取仍会拒绝。簇分配或目录更新中途发生 I/O 错误可能留下未挂接的簇或未完成的目录项，需要离线 `fsck` 修复；元数据写失败会令本次挂载后续写入报错，避免继续扩大不一致。现有 VFS 的覆盖式重命名先删除目标，后移动源；若后者失败，目标不会自动恢复。故障后的状态还需实现。

持续块设备写失败的 QEMU 注入已确认 `fsync` 返回 `EIO`，另一块盘仍可读，未成功刷出的修改没有误写到 FAT32 盘。单次设备写失败可能由 AHCI 重试成功，因而不能用它验证上层错误返回。目录项与 FAT 更新之间的故障状态还需分别验证。

另一项定点注入关闭块缓存，在为新文件分配簇时持续拒绝第二份 FAT 的对应扇区写入。`write` 返回 `EIO`，本次挂载后续创建也返回 `EIO`，既有文件仍可读，宿主 `fsck.fat -n` 检查通过。

命名故障注入用四个连续目录槽跨越扇区边界，让长文件名的三个长目录项写入后拒绝短目录项写入。创建返回 `EIO`，新文件不可见，旧文件可读，后续元数据写入被阻止；`fsck.fat -n` 报告一个可删除的孤立长文件名，说明这一路径需要离线修复。跨目录移动目录时，在新名字发布之后拒绝新父目录的 `..` 写入，移动返回 `EIO`，新名字被撤销，原目录及其文件仍可读，宿主 `fsck.fat -n` 通过。两种注入均在双 CPU QEMU/KVM 中完成；现有 VFS 的覆盖式重命名失败后不恢复原目标，仍是独立边界。

独立测试：

```sh
python3 tests/fat32_inplace_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_append_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_create_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_unlink_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_directory_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_resize_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_rename_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_case_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_time_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_write_fault_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_metadata_fault_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_namespace_fault_qemu.py --image target/images/<构建配置>/default/hdd.img
```
