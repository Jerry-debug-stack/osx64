# 原生 SDK 源码清单

`sources.tsv` 固定 **8 个 SDK 核心包**及独立的 GRUB 2.16 BIOS 工具包的版本、下载地址、SHA-256 和补丁。SDK 默认源码仍由开发机运行：

```sh
make get_srcs
```

默认把归档放进忽略的 `target/sdk-sources/downloads/`，把校验、解包和补丁后的源码放进 `target/sdk-sources/src/`。可用 `SRC_CACHE_DIR` 指向已有下载缓存；`SRC_WORK_DIR` 指定输出位置；`SRC_PACKAGES='newlib make'` 仅处理指定包；`SRC_PACKAGES=grub` 单独准备 GRUB。现有源码目录的准备标记若与记录的原包或补丁摘要不符，脚本会拒绝覆盖，需由使用者选择新的空目录。标记只记录准备时的输入，不能检测之后手工改动的源码。该目标不参与普通 `make`，也不把归档或构建目录加入 Git。

GRUB 的 Debian 原始源码包解包目录名与归档文件名不同，`sources.tsv` 的可选第六列固定其目录名为 `grub-2.16`。构建命令与产物见 [`../grub/README.md`](../grub/README.md)。

## 正在使用的 8 个包

| 版本 | 用途 | 源码补丁 |
| --- | --- | --- |
| GCC 16.2.0 | C/C++ 编译器、libgcc、libstdc++ | [`patches/gcc-16.2.0-osx64.patch`](patches/gcc-16.2.0-osx64.patch)：`libiberty/clock.c` 的返回类型；外部 `src/gcc-16.2.0` 含实验调试插桩，不使用 |
| binutils 2.47 | as、ld 和其余二进制工具 | 无仓库补丁 |
| newlib 4.6.0.20260123 | libc、libm、x86_64/osx64 接口 | [`patches/newlib-4.6.0.20260123-osx64.patch`](patches/newlib-4.6.0.20260123-osx64.patch) |
| GMP 6.3.0、MPFR 4.2.1、MPC 1.3.1 | GCC 的目标机数学依赖 | 无仓库补丁 |
| GNU Make 4.4.1 | 构建驱动 | [`patches/make-4.4.1-osx64.patch`](patches/make-4.4.1-osx64.patch)：dirent 长度与 libc 原型适配 |
| NASM 3.02 | 汇编器 | [`patches/nasm-3.02-osx64.patch`](patches/nasm-3.02-osx64.patch)：避开 newlib 的 endian 宏冲突 |

newlib 补丁由官方 tar 包与仓库已有的 `toolchain/newlib/src-4.6.0` 逐个**共有文件**及 osx64 新文件比较生成。旧仓库裁掉的其他 CPU 目录和 libgloss 没写入删除补丁，因此 `get_srcs` 生成的是完整上游树加 osx64 修改；日常 OS 构建仍用仓库内的裁剪树。`usr/newlib/` 的 syscall 适配、启动对象和补充头不属于上游补丁，最终 SDK 安装还要单独处理。

## 下载缓存里有、但本次核心 SDK 不使用的 14 个包

| 源包版本 | 状态 |
| --- | --- |
| dash 0.5.12 | `/bin/sh` 已由用户包提供；仅需重编 shell 时使用其源码 |
| sbase tar、xzdec 5.8.1、GNU patch 2.8 | 已在 `usr/sbase`、`usr/xzdec`、`usr/patch` 中接入默认用户包；原有 `usr/gzip` 也补了 `tar -xzf` 所需的管道接口。目标机可解包并打补丁，`get_srcs` 仍在开发机运行 |
| gawk 5.3.1、mawk 1.3.4.20250131 | 两种 awk 候选，构建时只需一个可用实现；本轮不编译它们 |
| m4 1.4.21、bison 3.8.2、flex 2.6.4 | 若重新生成 configure 或语法文件才需要；不属于当前核心源码构建结果 |
| diffutils 3.11、autoconf 2.69、automake 1.15.1、libtool 2.4.7、perl 5.40.2 | 构建辅助候选；本轮不纳入最终 SDK |

缓存共 **23 个** tar 包，原仓库外 `MANIFEST.md` 所写“20 个”已过时。上述 14 个包不由 `make get_srcs` 默认下载，也没有作为 osx64 SDK 补丁维护；不要把“已下载”理解为“真机已安装”。构建过程一旦证明某个辅助包是必要依赖，再把其精确版本、URL、哈希和补丁加入 `sources.tsv`。

## 真机使用边界

开发机准备源码后，可传入 8570p 的 `/root/sdk-src/`，真机在 `/root/sdk-build/` 编译，最终安装到持久的 `/opt/osx64-sdk/v3/`。命令与未验证的步骤见 [`FULL-SDK-BUILD.md`](FULL-SDK-BUILD.md)。旧 `tarx` 仍有 256 MiB 上限；默认用户包中的 `tar` 和 `xzdec` 不受该上限约束。源码下载和整套 `get_srcs` 自动准备流程仍属开发机阶段。
