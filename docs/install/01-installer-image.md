# 1. 从仓库源码制作安装镜像

这一步在 Linux 开发机的 osx64 仓库根目录进行。目标是一只
Legacy BIOS/MBR 安装 U 盘：BOOT 放 GRUB 与内核，SYSTEM 放
用户程序、持久目录及可在 osx64 上运行的原生 SDK。
磁盘布局见[布局约定](disk-layout.md)。烧录会覆盖目标 U 盘数据。

## 源码和构建目录

固定版本、哈希和补丁都在 `toolchain/native/`。下载归档、解包
源码、对象目录、GRUB 产物与 SDK 安装树分别位于仓库内的
`target/sdk-sources/downloads/`、`target/sdk-sources/src/`、
`target/build/`、`target/toolchain/grub/2.16/` 和
`sdk/root/opt/osx64-sdk/v2/`。`target/` 与 `sdk/` 均被 Git 忽略。
系统的 Git、GCC、Make、NASM、AWK、Bison、Flex、Python 3、curl、tar、
patch、sha256sum、parted、mke2fs、uuidgen 和 dd 是开发机
构建工具，不属于另一个 osx64 构建树。

## 构建顺序

从干净的 Linux 开发机检出开始，选择一个有足够空间的目录：

```sh
git clone git@github.com:Jerry-debug-stack/osx64.git
cd osx64
make get_srcs
SRC_PACKAGES=grub make get_srcs
make installer-image
IMAGE=$(make -s installer-image-path)
test -s "$IMAGE"
printf '%s\n' "$IMAGE"
```

已有仓库时从 `cd osx64` 开始。`make get_srcs` 准备九个 SDK 包，
第二次显式准备 GRUB；`make installer-image` **不会自动下载源码**。
`get_srcs` 会校验归档、建立可编辑的源码目录并应用仓库补丁；
已准备好的源码不会被覆盖。`installer-image` 会先构建本项目
newlib、完整原生 SDK 和 GRUB BIOS 工具包，再构建内核、用户包并
组装镜像。SDK 的组件顺序和配置缓存见
[原生 SDK 文档](../../toolchain/native/FULL-SDK-BUILD.md)。首次构建
GCC 会较慢；配置不变时各组件复用自己的对象目录。默认 SDK
并行度为 4，可用 `SDK_JOBS=数字` 调整。构建输入未改变时，
再次执行 `make installer-image` 会直接复用已发布的 SDK。

镜像在 `target/images/<配置>/<preset>/hdd-installer.img`，也可用上述
`installer-image-path` 查询绝对路径。`target/toolchain/grub/2.16/`
含供目标机运行的 `grub-mkimage`、`mkcore`、`boot.img` 和 BIOS 模块；
它会装进 SYSTEM 的 `/opt/osx64-grub/2.16/`。宿主构建时使用的 GRUB
工具位于 `target/build/toolchain/grub/host-install/`，不复制到目标机。

`make installer-image` 会构建内核、所选用户包和两分区镜像，
将 SDK 安装树与 GRUB 制盘工具放进 SYSTEM。它生成新的 BOOT、
SYSTEM UUID 并把 SYSTEM UUID 写入菜单。普通 `make all`
只生成不含 SDK 的 512 MiB 系统镜像；当前可用
`make image-grub-kit` 从仓库 GRUB 源码生成不含 SDK 的
512 MiB 启动验证镜像。带 SDK 镜像的容量是 2 GiB。

## 烧录

先用 `lsblk -o NAME,MODEL,SERIAL,SIZE,LOG-SEC,MOUNTPOINTS`
核对型号、序列号、容量和 512 字节逻辑扇区，卸载目标 U 盘的
全部分区。将下例路径替换为核对过的**整盘**设备，仍在保存
`IMAGE` 的同一个 shell 中执行：

```sh
USB_DISK=/dev/disk/by-id/REPLACE_WITH_VERIFIED_USB
test -b "$USB_DISK"
sudo dd if="$IMAGE" of="$USB_DISK" bs=4M conv=fsync status=progress
sync
```

写入后检查 BOOT 的菜单与内核，SYSTEM 的
`opt/osx64-sdk/v2/bin/gcc`、`opt/osx64-sdk/v2/sysroot/usr/lib/libc.a`
和 `opt/osx64-grub/2.16/bin/mkcore`。从 U 盘 Legacy 启动后，
确认系统挂载的是 U 盘的 SYSTEM UUID，再进入
[第二阶段](02-install-from-installer.md)。
