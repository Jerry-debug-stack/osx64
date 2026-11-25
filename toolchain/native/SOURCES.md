# SDK 源码与补丁

[sources.tsv](sources.tsv) 是版本、下载地址、SHA-256、解包目录和补丁的
唯一清单。`get_srcs` 只准备源码；它不编译或安装 SDK。默认处理
9 个 SDK 包，GRUB 需单独选择：

```sh
make get_srcs
SRC_PACKAGES=grub make get_srcs
```

归档位于 Git 忽略的 `target/sdk-sources/downloads/`，解包源码位于
`target/sdk-sources/src/`。`SRC_CACHE_DIR` 可指定现有归档缓存，
`SRC_WORK_DIR` 可指定另一个源码根目录，`SRC_PACKAGES` 可限制包名。
目录中的 `.osx64-source-ready` 记录原始归档和补丁摘要。标记匹配时
直接返回 `ready`，不下载或覆盖源码；不匹配时拒绝复用该目录。

## 源码目录中的 Git

有 Git 时，脚本按“校验归档 → 解包 → `git init` → 提交原始基线 →
应用补丁”的顺序准备新目录。补丁及后续本地修改保留为相对原始
归档的 Git 差异。没有 Git 时仍会校验、解包并应用补丁。

旧版脚本已生成但没有 `.git` 的目录，可用以下命令补建基线：

```sh
SRC_INIT_GIT_EXISTING=1 make get_srcs
```

这会临时解包同一份已校验归档，只把 `.git` 元数据移到现有源码树；
它不改动源码文件。需要归档在默认缓存中，或通过 `SRC_CACHE_DIR`
指定缓存。补建后可在单个源码目录运行 `git diff HEAD` 查看全部
已跟踪的改动；新文件先用 `git add -N 路径`，再用 `git diff HEAD`
生成补丁。不要把补丁提交进这个基线仓库，否则差异会消失。

## 当前清单

| 包 | 用途 | 本仓库补丁 |
| --- | --- | --- |
| GCC 16.2.0 | C/C++ 编译器 | [GCC 补丁](patches/gcc-16.2.0-osx64.patch) |
| binutils 2.47 | as、ld 等 | 无 |
| newlib 4.6.0.20260123 | libc、libm | [newlib 补丁](patches/newlib-4.6.0.20260123-osx64.patch) |
| GMP 6.3.0、MPFR 4.2.1、MPC 1.3.1 | GCC 构建依赖 | 无 |
| GNU Make 4.4.1 | make | [Make 补丁](patches/make-4.4.1-osx64.patch) |
| NASM 3.02 | 汇编器 | [NASM 补丁](patches/nasm-3.02-osx64.patch) |
| mawk 1.3.4-20260302 | 目标机运行上游 configure 的 AWK | [mawk 补丁](patches/mawk-1.3.4-20260302-osx64.patch) |
| GRUB 2.16 | BIOS 工具包 | [GRUB 补丁](patches/grub-2.16-osx64.patch) |

newlib 的 `get_srcs` 结果是完整上游树加 osx64 补丁；日常 OS 构建
使用另一个裁剪树 `toolchain/newlib/src-4.6.0/`。`usr/newlib/` 中的
启动对象、syscall 适配和补充头不在上游补丁里，组装 SDK 时仍需
单独纳入。各组件的实际构建覆盖范围见 [README.md](README.md)；
目标机实验步骤见 [FULL-SDK-BUILD.md](FULL-SDK-BUILD.md)。
