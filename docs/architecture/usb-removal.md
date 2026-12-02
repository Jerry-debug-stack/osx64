# USB 磁盘离线与对象引用

本页只描述当前实现的所有权和错误边界。手动 `usb unplug` 与无预告拔出
使用同一底层离线路径，但准入条件不同。

| 阶段 | 拥有者与动作 | 失败时保留什么 |
| --- | --- | --- |
| 注册 | 控制器拓扑线程拥有端口/Hub 设备树；块设备的注册引用、devfs inode 引用和分区对父盘的引用分别保留对象。 | 未注册的 USB 设备仍由拓扑线程回收。 |
| I/O 准入 | `block_disk_begin_io()` 在检查 `BLOCK_ONLINE` 前后增加 `in_flight_io`；读写、刷新结束时减少计数。文件页和块缓存另有页引用。 | 状态变为 `BLOCK_QUIESCING` 后，新请求直接失败；已准入请求继续到完成或控制器超时。 |
| 手动离线 | `block_disk_prepare_unplug()` 在 VFS 挂载锁和命名空间锁下检查磁盘/分区无打开文件、无活动挂载，再关闭准入门；`block_disk_flush_quiesced()` 等旧 I/O 完成并写回。 | 检查失败不改变状态；刷新失败且控制器仍正常时，`block_disk_cancel_unplug()` 重新开放磁盘。用户不得拔盘。 |
| 意外离线 | xHCI、EHCI、UHCI 的拓扑线程沿端口/Hub 子树调用 `block_disk_quiesce()`，取消对应地址的队列/活动请求，待回调退出后标记 `BLOCK_OFFLINE`。不要求先卸载或关闭文件。 | 控制器不能证明 DMA 已停止时，保留受其持有的 DMA 和设备结构，不能提前释放。 |
| 撤销注册 | `block_disk_unpublish()` 撤销 devfs/sysfs 名称和分区列表；已打开 fd、挂载 superblock、inode 及 dentry 可继续持有旧对象，但新 I/O 报错。永久离线时丢弃该盘文件页和块缓存的脏数据，并记录丢失数量；新插入的盘取得新对象和设备名。 | `umount` 仍要等旧 fd 关闭；不能把旧挂载自动接到新盘。 |

路径入口：`src/machine/{xhci,ehci,uhci}.c` 的拓扑及 detach 函数，
`src/machine/usb_scan.c` 的扫描/手动离线请求，`src/fs/block.c` 的准入、
状态和撤销注册，`src/fs/file_cache.c`、`src/fs/block_cache.c` 的离线清理。

块缓存写入 EIO 会设置 `cache_error`，拒绝新的缓存写入；脏块仍保留。
用户可显式 `fsync`/`sync` 重试，成功刷完该盘脏块才清除错误门。
QEMU 的单次 USB 写入 EIO 用例验证了先报错、显式同步后再次写入和
重挂读取成功。

当前未完成：EHCI 挂载读取仍可能在异步调度退休交接中停用控制器；
UHCI 的慢速重新枚举可能超过 `usb scan` 的 30 秒等待，但设备稍后注册；
EHCI/UHCI 的重复扫描与拔盘交错仍缺定点验证。以上均不能由 xHCI、UHCI
已有的 19 步用例推断为通过。
