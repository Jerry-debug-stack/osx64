# 3. 在 8570p 上从准备好的源码编译

本阶段以[第一阶段](01-installer-image.md)的安装盘或[第二阶段](02-install-from-installer.md)的内置盘系统启动。使用包含 mawk 的新版安装 SDK：`/opt/osx64-sdk/current` 是编译种子，提供 GCC/G++、GNU Make、binutils、NASM 和 AWK。目标机接收开发机已校验、解包和打补丁的 SDK 源码，以及开发机已构建的 GRUB BIOS 工具包；不运行 `get_srcs` 或下载源码。

## 开发机准备源码

在 Linux 开发机的 osx64 仓库根目录执行：

```sh
make prepare-target-sources
make target-source-bundle
```

第一个入口读取 `toolchain/native/sources.tsv`，准备 GCC、binutils、newlib、GMP、MPFR、MPC、Make、NASM、mawk 和 GRUB。第二个入口先运行开发机的 `grub-kit` 构建，再生成 `target/transfer/osx64-target-sources.tar`。归档包含当前仓库代码、目标机要编译的 `target/sdk-sources/src/` 源码，以及完整的 `target/toolchain/grub/2.16/`；GRUB 源码、开发机对象文件、镜像、SDK 安装树和 Git 历史不进入归档。它是普通未压缩 tar，便于目标机直接解开。将该文件复制到一只可由 8570p 读取的 U 盘。

打包时会把仓库内的头文件符号链接展开为普通文件，因为目标机的
`tar` 为防止归档路径越界而拒绝解包链接。旧源码包如果在
`include/uerror.h` 报此错误，应重新运行 `make target-source-bundle`
并替换 U 盘上的归档；不需要关闭目标机的链接检查。

源码及其本地修改必须在**打包前**放入开发机的源码树；目标机构建只读取包中的工作树，不重新套补丁，因此不会覆盖源码修改。仓库的 `toolchain/native/patches/` 和 `sources.tsv` 也随包保留，供以后对照。

## 目标机编译

将装有源码包的 U 盘挂载到目标机后，直接从 U 盘上的 tar 顺序读取，
把文件解到内置盘。不要先将整个 tar 复制到 `/root`：当前 ext2
实现尚无三级间接块；如果 SYSTEM 使用 1 KiB 文件系统块，单文件
最多 67,383,296 字节，大源码包会在此处报 `Value too large for
defined data type`。下面的 `SOURCE_TAR` 应指向实际 U 盘文件，
不要写死设备编号：

```sh
SOURCE_TAR=/path/to/osx64-target-sources.tar
mkdir -p /root/osx64-src
tar -xf "$SOURCE_TAR" -C /root/osx64-src
cd /root/osx64-src
sh -c "SED=/bin/sed make target-sdk"
sh -c "make target-stage"
sh -c "make -s target-stage-path"
```

`make target-build` 按顺序执行 `target-sdk`、`target-stage`。可用 `SDK_JOBS=2 make target-sdk` 调整并发。两个入口会先确认运行系统是 osx64、种子 SDK 有 GCC/G++/AWK，并编译、运行一个小型 C 程序，避免把不可用的种子编译器带入长时间构建。

`target-sdk` 首先从仓库中的裁剪 newlib 源码重编 libc、libm 和启动对象，然后从准备好的源码重编 GMP、MPFR、MPC、binutils、Make、NASM、mawk 和 GCC C/C++。对象留在 `target/build/native-sdk/`；安装候选树在 `target/build/native-sdk/package/`；全部必需文件存在后发布到 `sdk/root/opt/osx64-sdk/v3/`。它不会改动当前 `/opt/osx64-sdk/current`，也不会自动安装 v3。

GRUB BIOS 工具包不参与目标机编译。解包后它位于 `target/toolchain/grub/2.16/`，包含 `boot.img`、`i386-pc/` 模块、原生 `grub-mkimage` 和 `mkcore`；[第四阶段](04-install-target-build.md)从这个位置复制并生成新盘的 `core.img`。

`target-stage` 使用当前已安装的 SDK，生成内核、所选 preset 的用户程序和如下暂存树，不调用 Linux 的 `makeiso.sh`：

| 产物 | 仓库内位置 |
| --- | --- |
| 内核 | `target/build/<配置>/kernel/kernel.elf` |
| 用户包 | `target/stage/<配置>/<preset>/system/os/` |
| BOOT 与 SYSTEM 暂存树 | `target/stage/<配置>/<preset>/image-layout/{boot,system}/` |
| 本次重编的 SDK | `sdk/root/opt/osx64-sdk/v3/` |
| 开发机预编的 GRUB BIOS 工具包 | `target/toolchain/grub/2.16/` |

`target-stage-path` 给出实际暂存树路径，避免猜测配置哈希。`target-stage` 对用户包里的 patch、xzdec 构建使用目标机的构建三元组；普通 `make all` 仍是 Linux 镜像入口，不应在目标机调用。

## 验收和边界

先确认种子 GCC 在目标机能编译、链接并运行一个小程序，再检查 `target-sdk` 的 `gcc/g++/cc1/cc1plus`、libc、libstdc++ 和暂存树中的内核与用户程序。新的 v3 只是待安装结果；将它安装到持久 `/opt` 并切换 `current` 是单独操作。

本流程使用开发机预编的 GRUB 工具包，目标机不重编 GRUB。`target-sdk` 和 `target-stage` 的真实运行仍须在 8570p 上完成，开发机的构建成功不能代替该验收。
