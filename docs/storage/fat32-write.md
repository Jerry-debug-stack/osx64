# FAT32 写入进度

已有文件目前支持**不改变长度**的覆盖写。读写经同一卷互斥锁串行化，避免一个扇区的读、改、写与另一条路径交错；不同大小写拼法指向同一个活动 inode。`fsync` 与 `O_SYNC` 会刷新该盘的块缓存和设备缓存，`sync` 仍由全局同步路径处理。QEMU 写入后由宿主 `fsck.fat` 和 `mtools` 读回验证。

尚未支持：EOF 后追加、扩大或缩短文件、创建和删除目录项、重命名；`O_TRUNC` 返回只读错误，尝试从 EOF 写入返回无空间错误。FAT 元数据在此阶段不修改。卷内写入生命周期、大小写折叠和故障后状态仍需完整实现，故不能把该阶段当作完整的可写 FAT32。

独立测试：

```sh
python3 tests/fat32_inplace_qemu.py --image target/images/<构建配置>/default/hdd.img
```
