# osx64

一个用于学习的 x86-64 多核操作系统。内核包含进程调度、虚拟内存、VFS/ext2、TTY、AHCI、USB 和 IPv4 网络。

## 基本结构
1. 对于启动阶段,本项目使用grub multiboot load自制内核.随后,进入IA32e模式,转向高半地址空间,作为内核空间
2. 在时钟中断源上,本项目使用高精度HPET作为统一时间基准,利用精确TSC-deadline timeout,使用纯time机制.相比于beginner期使用的fixed frequency timeout,在减少不必要中断的同时,允许了高精度定时
3. 在硬件层上,我们对串口,AHCI有了基础支持.USB硬盘目前尚可使用,但稳定性不足.IPv4网络提供TCP、UDP和socket接口
4. 在block层上,我们采用了基础的cache机制,很大程度上优化了读写性能.但在sync和fsync的处理上,过于粗暴
5. 在VFS上,我们有了基本的实现,并发性能目前不是瓶颈.硬盘上文件系统的支持目前限于ext2.对于命名或匿名pipe也有了支持
6. 系统支持signal投递,高精度时间戳,等
7. 对于libc,我们对newlib进行了一定移植,使得很多现有生态的程序的运行成为可能,例如本项目移植的sbase,dash,tinyssh,tls等
8. 对于sh,为互动方便,目前boot sh是自写的一个"osh",为真正允许全量基本语法,将/bin/sh映射向移植的dash
9. 对于system services,有初步的管理机制(/usr/service)

另外,重要一点,我们尝试了**gcc,binutils,nasm,grub**等的移植,有望实现全量级别自举,即**在os上,不仅能跑起来gcc等编译工具,编译这个os,还能编译这些工具本身**

因而我们将OS files分为几部分
1. kernel与核心用户程序
2. grub
3. sdk(包含gcc等工具)

## 文件结构

### 硬盘端
MBR盘,两个分区
1. BOOT分区(ext2),用于存放grub,boot.cfg,以及kernel.elf
2. SYSTEM分区(ext2),用于存放文件

### 运行时映射
| 路径 | 来源与用途 |
| --- | --- |
| `/` | RAMFS；启动时建立 |
| `/persist` | SYSTEM 分区挂载点；内部存放 `/persist/os/<版本>` |
| `/run/os` | 当前用户程序版本；磁盘启动时链接到 `/persist/os/<版本>`，PXE 用户包启动时是 RAMFS |
| `/bin`、`/usr/bin` | 指向 `/run/os/bin`，用户程序的稳定执行路径 |
| `/etc`、`/var` | 分别指向 `/persist/etc`、`/persist/var`；本机配置与日志跨版本保留 |
| `/root` | 指向 `/persist/home/root`；root 的家目录 |
| `/opt`、`/usr/local` | 分别指向 `/persist/opt`、`/persist/local`；可选工具包与本机安装的入口 |
| `/usr/include` | 指向可选 SDK 的 `/opt/osx64-sdk/current/sysroot/usr/include` |
| `/boot` | BOOT 分区挂载点；GRUB 运行文件、`boot.cfg` 和版本内核 |

用户程序按包构建，镜像内的版本目录为 `/persist/os/<版本>/bin`，运行时通过 `/run/os` 选择版本(通过symlink指向)；公开的命令路径是 `/bin` 和 `/usr/bin`。

## 构建与运行

当前构建入口与安装阶段分别见下列文档；源码、补丁和构建产物均以本仓库为根：

两种使用路径:
1. 制作带 SDK 的安装 U 盘、安装内置盘、目标机自编译及再次安装按顺序列在 [安装文档](docs/install/README.md)；扇区和文件位置见 [磁盘布局](docs/install/disk-layout.md)。
    作者本人使用一台惠普Elitebook 8570p(有串口,网络支持)
2. 使用 QEMU（默认启用 KVM；无 KVM 时可用 `QEMU_ACCEL=tcg QEMU_CPU=max`）

具体地:
`make run` 启动图形窗口和 COM1 终端，`make run_headless` 在当前终端连接独立的串口 shell；

## 一些用户态与编译约定
`make` 生成含 GRUB 与 ext2 分区的 raw 硬盘镜像 `target/images/<配置>/default/hdd.img`，内核 ELF 位于 `target/build/<配置>/kernel/kernel.elf`。`usr/pkglist` 登记可构建的包，`usr/presets/default.mk` 选择默认镜像中的包。`make run` 与 `make run_headless` 都会先增量构建镜像。

newlib 源码在 `toolchain/newlib/`；`make` 会按需构建它，也可单独运行 `make newlib`。编译中间产物在 `target/build/toolchain/newlib/`，头文件和静态库安装在 `target/sysroot/newlib/`；`make clean` 会清除这两处。移植说明见 [newlib 构建](toolchain/newlib/README.md)。

图形键盘使用 PTY 0–7（Alt+F1 至 Alt+F8），串口使用 PTY 8。8570p 真机的 PXE、DHCP/TFTP 和路由入口见 [主机开发环境](host/8570p/README.md)。

SDK 和 GRUB 的工具链目录约定见 [本机工具链](toolchain/native/README.md)；它们不进入默认用户包或磁盘镜像。

## 用户程序

`/bin/sh` 是 dash 0.5.12，供 POSIX 脚本和 SDK 构建使用。图形 TTY、串口和 SSH 仍运行自写的 `/bin/osh`，保留行编辑、历史和 `path`、`setname`、`ll` 等命令；其余程序通过 PATH 启动。`usr/base` 提供基础管理工具，新lib 已支持硬链接、symlink（ramfs/ext2 fast symlink）、常用 `*at` 路径操作，以及纯 root 下的最小权限接口（`chmod/chown/getuid/setuid/umask` 等）；`usr/sbase` 已移植大部分 sbase 工具（含 `rm/cp/mv/ls/touch/find/grep/sed/chmod/chown` 等），并保持 root-only 语义。设备命令由 `usr/devmgr` 和 `usr/usb` 提供，例如 `usb scan` 与 `usb unplug /dev/sdX`。系统与用户服务分别由 `usr/service` 管理。

原生用户 ABI 返回 `OS_ERR_*`；`newlib_hello` 和选定的 sbase 工具直接链接 newlib。

用户地址布局定义在 `usr/include/user_layout.h`。ELF 装载器只接受静态 x86-64 `ET_EXEC`；装载段总量上限为 64 MiB(可调)。图形终端需要 GRUB 提供至少 800×600 的 32 位 RGB 帧缓冲模式。硬件支持与兼容性以实际设备测试结果为准。

## 许可证

项目自写代码采用 [MIT 许可证](LICENSE)。仓库内移植和附带的第三方源码保留各自许可证；发布源码、镜像或 SDK 时请同时阅读 [第三方许可证清单](THIRD_PARTY_LICENSES.md) 并保留相应声明。

## 设计与历史测量

- [锁分类](docs/architecture/lock-classification.md)与[锁清册](docs/architecture/lock-inventory.md)：记录审查时的锁协议和调用关系，带有基线日期。
- [块缓存设计](docs/storage/block-writeback-cache.md)：记录写回边界与一致性选择。
- [8570p AHCI、网络测量](docs/bench/results-2026-11-15.md)：历史结果，不代表当前版本的吞吐。
- [宿主 ASIX 网卡资料](host/8570p/asix/README.md)：固定上游源码提交与本地补丁。
