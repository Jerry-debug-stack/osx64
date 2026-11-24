# osx64

一个用于学习的 x86-64 多核操作系统。内核包含进程调度、虚拟内存、VFS/ext2、TTY、AHCI、USB 和 IPv4 网络；用户程序按包构建，并安装到镜像的 `/root/os/bin`。这是当前代码的入口说明；早期任务清单可从 Git 历史查阅。

## 构建与运行

`make` 生成含 GRUB 与 ext2 分区的 raw 硬盘镜像 `target/images/<配置>/default/hdd.img`，内核 ELF 位于 `target/build/<配置>/kernel/kernel.elf`。`usr/pkglist` 登记可构建的包，`usr/presets/default.mk` 选择默认镜像中的包。`make run` 启动图形窗口和 COM1 终端，`make run_headless` 在当前终端连接独立的串口 shell；两者都会先增量构建镜像。

newlib 源码在 `toolchain/newlib/`；`make` 会按需构建它，也可单独运行 `make newlib`。编译中间产物在 `target/build/toolchain/newlib/`，头文件和静态库安装在 `target/sysroot/newlib/`；`make clean` 会清除这两处。移植说明见 [newlib 构建](toolchain/newlib/README.md)。

图形键盘使用 PTY 0–7（Alt+F1 至 Alt+F8），串口使用 PTY 8。8570p 真机的 PXE、DHCP/TFTP 和路由入口见 [主机开发环境](host/8570p/README.md)。

## 用户程序

Shell 内建 `cd`、`path`、`setname`、`exit`、`echo`、`pwd`、`ll`、`jobs`、`wait` 和 `kill`；其余程序通过 PATH 启动。`usr/base` 提供基础管理工具，新lib 已支持硬链接、symlink（ramfs/ext2 fast symlink）、常用 `*at` 路径操作，以及纯 root 下的最小权限接口（`chmod/chown/getuid/setuid/umask` 等）；`usr/sbase` 已移植大部分 sbase 工具（含 `rm/cp/mv/ls/touch/find/grep/sed/chmod/chown` 等），并保持 root-only 语义。设备命令由 `usr/devmgr` 和 `usr/usb` 提供，例如 `usb scan` 与 `usb unplug /dev/sdX`。系统与用户服务分别由 `usr/service` 管理。

原生用户 ABI 返回 `OS_ERR_*`；`newlib_hello` 和选定的 sbase 工具直接链接 newlib。它不支持直接运行 Linux 二进制文件。

## 当前边界

块设备节点 `/dev/sdX` 的 `read/write/lseek/fstat` 使用 POSIX 字节语义；块核心仍使用 LBA/扇区计数。sbase `dd` 可以直接按字节写 MBR 和 core，但裸盘写入仍是 root/独占操作，不加设备级并发锁。详见 [字节流块 I/O 设计](../osx64-docs/block-byte-io-design.md)。

用户地址布局定义在 `usr/include/user_layout.h`。ELF 装载器接受静态 x86-64 `ET_EXEC`，不装载动态链接器或共享库；装载段总量上限为 64 MiB。图形终端需要 GRUB 提供至少 800×600 的 32 位 RGB 帧缓冲模式。硬件支持与兼容性以实际设备测试结果为准。
