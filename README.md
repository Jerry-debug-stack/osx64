# osx64

一个用于学习的 x86-64 多核操作系统。内核包含进程调度、虚拟内存、VFS/ext2、TTY、AHCI、USB 和 IPv4 网络。用户程序按包构建，镜像内的版本目录为 `/persist/os/<版本>/bin`，运行时通过 `/run/os` 选择版本；公开的命令路径是 `/bin` 和 `/usr/bin`。这是当前代码的入口说明；早期任务清单可从 Git 历史查阅。

## 构建与运行

`make` 生成含 GRUB 与 ext2 分区的 raw 硬盘镜像 `target/images/<配置>/default/hdd.img`，内核 ELF 位于 `target/build/<配置>/kernel/kernel.elf`。`usr/pkglist` 登记可构建的包，`usr/presets/default.mk` 选择默认镜像中的包。`make run` 启动图形窗口和 COM1 终端，`make run_headless` 在当前终端连接独立的串口 shell；两者都会先增量构建镜像。

newlib 源码在 `toolchain/newlib/`；`make` 会按需构建它，也可单独运行 `make newlib`。编译中间产物在 `target/build/toolchain/newlib/`，头文件和静态库安装在 `target/sysroot/newlib/`；`make clean` 会清除这两处。移植说明见 [newlib 构建](toolchain/newlib/README.md)。

图形键盘使用 PTY 0–7（Alt+F1 至 Alt+F8），串口使用 PTY 8。8570p 真机的 PXE、DHCP/TFTP 和路由入口见 [主机开发环境](host/8570p/README.md)。

## 运行时目录

| 路径 | 来源与用途 |
| --- | --- |
| `/` | RAMFS；启动时建立公开路径，不承载持久数据 |
| `/persist` | SYSTEM 分区挂载点；内部存放 `/persist/os/<版本>` |
| `/run/os` | 当前用户程序版本；磁盘启动时链接到 `/persist/os/<版本>`，PXE 用户包启动时是 RAMFS |
| `/bin`、`/usr/bin` | 指向 `/run/os/bin`，用户程序的稳定执行路径 |
| `/etc`、`/var` | 分别指向 `/persist/etc`、`/persist/var`；本机配置与日志跨版本保留 |
| `/root` | 指向 `/persist/home/root`；root 的家目录 |
| `/opt`、`/usr/local` | 分别指向 `/persist/opt`、`/persist/local`；可选工具包与本机安装的入口 |
| `/usr/include` | 指向可选 SDK 的 `/opt/osx64-sdk/current/sysroot/usr/include` |
| `/boot` | BOOT 分区挂载点；GRUB 运行文件、`boot.cfg` 和版本内核 |

原来的系统文件位于 SYSTEM 分区根下；挂载点从 `/root` 改成 `/persist` 后，`os`、`etc`、`var` 等磁盘目录本身不需移动。新的 `/root` 是真正的家目录；旧 SYSTEM 根目录中的私人文件仍在 `/persist`，不会自动搬进家目录。已有安装必须同时更新内核和用户程序包，因为旧程序仍使用旧绝对路径。SDK 和 GRUB 的工具链目录约定见 [本机工具链](toolchain/native/README.md)；它们不进入默认用户包或磁盘镜像。

## 用户程序

`/bin/sh` 是 dash 0.5.12，供 POSIX 脚本和 SDK 构建使用。图形 TTY、串口和 SSH 仍运行自写的 `/bin/osh`，保留行编辑、历史和 `path`、`setname`、`ll` 等命令；其余程序通过 PATH 启动。`usr/base` 提供基础管理工具，新lib 已支持硬链接、symlink（ramfs/ext2 fast symlink）、常用 `*at` 路径操作，以及纯 root 下的最小权限接口（`chmod/chown/getuid/setuid/umask` 等）；`usr/sbase` 已移植大部分 sbase 工具（含 `rm/cp/mv/ls/touch/find/grep/sed/chmod/chown` 等），并保持 root-only 语义。设备命令由 `usr/devmgr` 和 `usr/usb` 提供，例如 `usb scan` 与 `usb unplug /dev/sdX`。系统与用户服务分别由 `usr/service` 管理。

原生用户 ABI 返回 `OS_ERR_*`；`newlib_hello` 和选定的 sbase 工具直接链接 newlib。它不支持直接运行 Linux 二进制文件。

## 当前边界

块设备节点 `/dev/sdX` 的 `read/write/lseek/fstat` 使用 POSIX 字节语义；块核心仍使用 LBA/扇区计数。sbase `dd` 可以直接按字节写 MBR 和 core，但裸盘写入仍是 root/独占操作，不加设备级并发锁。详见 [字节流块 I/O 设计](../osx64-docs/block-byte-io-design.md)。

用户地址布局定义在 `usr/include/user_layout.h`。ELF 装载器接受静态 x86-64 `ET_EXEC`，不装载动态链接器或共享库；装载段总量上限为 64 MiB。图形终端需要 GRUB 提供至少 800×600 的 32 位 RGB 帧缓冲模式。硬件支持与兼容性以实际设备测试结果为准。
