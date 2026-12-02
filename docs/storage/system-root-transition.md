# SYSTEM 根文件系统启动顺序

内核先以 RAMFS 建立早期 `/`，注册 `/dev` 和 `/sys`，再扫描块设备。此时
内核任务尚未取得专属的 root/cwd 引用；它们的绝对路径查找使用 VFS 当前根。

找到 GRUB `root=UUID=` 指定的 SYSTEM 分区后，内核暂时把它挂在早期
`/persist`，在 SYSTEM 上准备 `/dev`、`/sys`、`/run`、`/tmp`、`/boot`、
`/mnt`、`/usr/lib`。持有挂载锁和命名空间写锁时，它将 SYSTEM 的挂载根
提升为 `/`，把现有 devfs/sysfs 挂接到新根，解除 SYSTEM 对早期
`/persist` 的父挂载关系。对新根的切换和挂载点迁移对并发路径查找不可见。
根挂载没有父挂载点，因此 `umount /` 返回 busy。

切换后，`/run`、`/tmp` 分别挂载 RAMFS；`/run/os` 在临时 `/run`
内建立。随后内核在 SYSTEM 所在物理盘上查找唯一活动 BOOT 分区，
校验 `osx64-boot.marker`，挂到新根的 `/boot`。磁盘启动时，`/run/os`
链接到 SYSTEM 上的 `/os/<版本>`；网络用户包启动时，`/run/os`
挂载 RAMFS 并装入模块。版本选择完成后，才建立持久公共链接、加载字体、
初始化 PTY 和启动服务。

| 路径 | 来源 |
| --- | --- |
| `/`、`/os`、`/etc`、`/var`、`/home/root`、`/opt`、`/local` | SYSTEM ext2；配置、日志、密钥及 SDK 随重启保留 |
| `/dev`、`/sys` | 从早期根迁移的现有 devfs/sysfs 挂载 |
| `/run`、`/tmp` | 每次启动重新建立的 RAMFS |
| `/boot` | 同盘 BOOT ext2，包含 `boot.cfg` 和各版本内核 |
| `/root`、`/usr/local` | SYSTEM 上的链接，分别指向 `/home/root`、`/local` |
| `/bin`、`/usr/bin` | SYSTEM 上的链接，最终指向临时 `/run/os/bin` |
| `/usr/include` | SYSTEM 上的链接，指向可选 SDK 的头文件目录 |

公共链接在首次启动时创建；以后启动核对已有链接目标，不覆盖不同的
持久目录或链接。早期 RAMFS 仍由 VFS 保持内部引用，但不再是用户可见的
根，也不会交给随后启动的用户任务。启动期间 SYSTEM 创建目录或根切换
失败时内核停止启动，不退回旧根以避免服务写入临时 RAMFS。
