# FAT32 写入进度

已有文件支持覆盖和从当前 EOF 追加，必要时分配新簇并更新两份 FAT、FSInfo 和短目录项中的大小。目录项大小在数据写入后发布。读写经同一卷互斥锁串行化，避免一个扇区的读、改、写与另一条路径交错；不同大小写拼法指向同一个活动 inode。`fsync` 与 `O_SYNC` 会刷新该盘的块缓存和设备缓存，`sync` 仍由全局同步路径处理。QEMU 写入后由宿主 `fsck.fat` 和 `mtools` 读回验证。

尚未支持：从文件末尾以外的位置稀疏扩展、缩短文件、创建和删除目录项、重命名；`O_TRUNC` 仍返回只读错误。簇分配中途发生 I/O 错误可能留下未挂接的簇，需要离线 `fsck` 回收；元数据写失败会令本次挂载后续写入报错，避免继续扩大不一致。卷内写入生命周期、大小写折叠和故障后状态仍需完整实现，故不能把该阶段当作完整的可写 FAT32。

独立测试：

```sh
python3 tests/fat32_inplace_qemu.py --image target/images/<构建配置>/default/hdd.img
python3 tests/fat32_append_qemu.py --image target/images/<构建配置>/default/hdd.img
```
