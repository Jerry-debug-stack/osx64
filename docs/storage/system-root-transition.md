# SYSTEM 直接成为 `/`：启动路径清单

本页记录现有启动依赖，供切换磁盘根时逐项处理。当前实现仍以 RAMFS 为
`/`、SYSTEM 为 `/persist`；本页不改变运行行为。

## 当前顺序

1. `init_fs_mem()` 创建 RAMFS 根，在其下建立 `/dev`、`/sys` 挂载点，
   挂载 devfs/sysfs，并建立 `/mnt`、`/boot`、`/run/os`、`/tmp`、
   `/persist`、`/usr/lib`。这时 `init_cwd_for_started_tasks()` 已把
   现存内核任务的 `root/cwd` 指向 RAMFS 根。
2. PCI 枚举及块设备探测之后，`read_partitions()` 注册分区；
   `mount_root()` 按 `root=UUID=` 找到 SYSTEM，挂在 `/persist`，再从
   同盘活动分区中校验 BOOT marker 并挂在 `/boot`。
3. 磁盘启动时，`boot_user_release_init()` 检查所选版本的 `osh/sh`，
   把 `/run/os` 改为指向 `/persist/os/<版本>` 的链接。网络用户包启动时，
   `boot_user_bundle_mount()` 把模块内容解压到挂在 `/run/os` 的 RAMFS。
4. `boot_public_paths_init()` 建立持久目录和公共链接，然后加载字体、
   初始化 PTY，最后启动服务管理器和图形控制台。

## 绝对路径与归属

| 路径 | 当前来源 | 切换后的归属与依赖 |
| --- | --- | --- |
| `/` | 早期 RAMFS | SYSTEM 的 ext2 根；切换前不能启动用户任务 |
| `/dev`、`/sys` | RAMFS 根上的 devfs/sysfs 挂载 | 在新根重新接入现有挂载，保留已注册设备与 sysfs 对象 |
| `/run`、`/tmp` | RAMFS 根上的普通目录 | 新根上的独立临时 RAMFS；`/run/os` 的网络用户包仍须可挂载 |
| `/boot` | RAMFS 根上的 BOOT 挂载 | 在新根接入 BOOT；`osctl` 读取 `/boot/boot.cfg` 和内核目录 |
| `/run/os` | 磁盘版本链接或用户包 RAMFS | 保留两种来源，字体在其确定后才读取 `/run/os/share/fonts/unifont-bmp.bin` |
| `/etc`、`/var`、`/home/root`、`/opt`、`/local` | SYSTEM 的对应目录，经 `/persist` 链接暴露 | 直接使用 SYSTEM 目录；服务定义、日志、SSH 密钥、网络配置及 SDK 均在这些目录下 |
| `/bin`、`/usr/bin` | 指向所选版本的 `/run/os/bin` | 保留链接；服务启动、SSH 命令 Shell、用户 PATH 均依赖它 |
| `/usr/include`、`/usr/local` | 分别指向 SDK sysroot 和 `/persist/local` | 前者仍指向 `/opt/osx64-sdk/current/...`，后者指向 `/local` |

`/etc/services/system` 的默认服务定义来自所选用户包；
`/etc/services/user`、`/etc/ssh`、`/etc/network`、`/var/log/service-manager`
属于 SYSTEM 的持久数据。`serviced` 在 `service_runner` 中从
`boot_user_root()/bin/serviced` 启动，因而必须晚于版本选择和 `/dev/null`
接入。`screen_load_font()`、PTY 和 `display_server` 也必须晚于路径切换。

## VFS 与任务引用约束

- 现有 `vfs_mount()` 只能把新 superblock 挂到空目录；它拒绝在当前
  根 dentry 上再次挂载。直接把 `/persist` 字符串改成 `/` 不会切换根。
- `vfs_mgr.root` 持有早期 RAMFS 根；所有启动前创建的内核任务还持有
  各自的 `root/cwd` dentry 与 superblock 引用。`fork` 会继承这两项。
  根切换必须更新这些引用，不能只改 `vfs_mgr.root`。
- SYSTEM 当前是 `/persist` 挂载，其 `sb->root` 与 `sb->mountpoint`、
  挂载点 `mounted_here`、全局挂载链和分区 `mounted_sb` 都参与生命周期。
  将它设为根需要明确定义“根挂载无父挂载点”的释放路径。
- BOOT、devfs、sysfs 以及网络用户包的挂载目前都挂在早期 RAMFS
  树下。迁移前应固定对象并阻止并发路径解析，再逐个接到新根；切换后
  才能释放早期 RAMFS。普通内核线程已启动，不能假定它没有旧引用。
- `getcwd()` 通过挂载根的 `sb->mountpoint` 回溯到任务根；切换后
  SYSTEM 根不应再回溯到旧 `/persist`。文件描述符若在切换前打开，
  仍需有明确的关闭或引用迁移顺序。

镜像的 SYSTEM 分区已包含 `/os`、`/etc`、`/var`、`/home/root`、
`/opt`、`/local`。制盘与安装文档当前仍描述 `/persist` 布局；实现
切换后应同步更新这些文档和 `osctl`、`release_select.h` 等路径常量。
