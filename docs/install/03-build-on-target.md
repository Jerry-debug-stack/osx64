# 3. 在 8570p 上从准备好的源码编译

本阶段以[第一阶段](01-installer-image.md)的安装盘或[第二阶段](02-install-from-installer.md)的内置盘系统启动。使用包含 mawk 的新版安装 SDK：`/opt/osx64-sdk/current` 是编译种子，提供 GCC/G++、GNU Make、binutils、NASM 和 AWK。目标机只接收开发机已校验、解包和打补丁的源码，不运行 `get_srcs`、不下载源码，也不使用开发机的对象文件。

## 开发机准备源码

在 Linux 开发机的 osx64 仓库根目录执行：

```sh
make prepare-target-sources
make target-source-bundle
```

第一个入口读取 `toolchain/native/sources.tsv`，准备 GCC、binutils、newlib、GMP、MPFR、MPC、Make、NASM、mawk 和 GRUB，并用开发机上的 Bison、Flex、Python 生成 GRUB 的语法 C 文件及配置数据。第二个入口生成 `target/transfer/osx64-target-sources.tar`，包含当前仓库代码、`target/sdk-sources/src/` 中的已准备源码及 `target/sdk-sources/generated/grub-2.16/`；不含开发机的对象文件、镜像、SDK 安装树或 Git 历史。它是普通未压缩 tar，便于目标机直接解开。将该文件复制到一只可由 8570p 读取的 U 盘。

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

`target-sdk` 首先从仓库中的裁剪 newlib 源码重编 libc、libm 和启动对象，然后从准备好的源码重编 GMP、MPFR、MPC、binutils、Make、NASM、mawk 和 GCC C/C++。这些对象留在 `target/build/native-sdk/`；安装候选树在 `target/build/native-sdk/package/`；全部必需文件存在后发布到 `sdk/root/opt/osx64-sdk/v3/`。随后它使用当前已安装的种子 SDK，在目标机从 GRUB 源码编译 i386-pc BIOS 文件、模块及原生 `grub-mkimage`、`mkcore`，发布到 `sdk/root/opt/osx64-grub/2.16/`。它不会改动当前 `/opt/osx64-sdk/current` 或已安装的 GRUB 工具包。

若 SDK 已编好、只需重做 GRUB，可运行 `sh -c "make target-grub"`；对象位于 `target/build/native-grub/`，配置变化会重建此对象树。目标机不需要 Python、Bison 或 Flex：脚本只读取开发机预生成的 C 文件，意外触发上游生成器会报错。

`target-stage` 使用当前已安装的 SDK，生成内核、所选 preset 的用户程序和如下暂存树，不调用 Linux 的 `makeiso.sh`：

| 产物 | 仓库内位置 |
| --- | --- |
| 内核 | `target/build/<配置>/kernel/kernel.elf` |
| 用户包 | `target/stage/<配置>/<preset>/system/os/` |
| BOOT 与 SYSTEM 暂存树 | `target/stage/<配置>/<preset>/image-layout/{boot,system}/` |
| 本次重编的 SDK | `sdk/root/opt/osx64-sdk/v3/` |
| 本次重编的 GRUB BIOS 工具包 | `sdk/root/opt/osx64-grub/2.16/` |

`target-stage-path` 给出实际暂存树路径，避免猜测配置哈希。`target-stage` 对用户包里的 patch、xzdec 构建使用目标机的构建三元组；普通 `make all` 仍是 Linux 镜像入口，不应在目标机调用。

## 验收和边界

先确认种子 GCC 在目标机能编译、链接并运行一个小程序，再检查 `target-sdk` 的 `gcc/g++/cc1/cc1plus`、libc、libstdc++ 和暂存树中的内核与用户程序。新的 v3 只是待安装结果；将它安装到持久 `/opt` 并切换 `current` 是单独操作。

GRUB 的 parser/lexer C 文件和 Python 配置数据由开发机准备；`grub-mkimage`、`boot.img`、`kernel.img` 与 BIOS 模块由目标机编译。生成的工具包供[第四阶段](04-install-target-build.md)使用。QEMU 编译不能代替 8570p 真机验收；`target-sdk` 和 `target-stage` 在真机上的完整运行仍需确认。
