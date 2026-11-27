# 仓库内完整 SDK 构建

从 `sources.tsv` 的固定源码出发，在仓库内依次构建 Linux 上运行的交叉工具、osx64 运行库、osx64 上运行的工具，最后组装 `sdk/root/opt/osx64-sdk/v2/`。对象位于 `target/build/sdk/`。

目标机链接需要区分：只编译；不要求 `main`、不能在 Linux 执行的 configure 探测链接；以及带 `crt0` 和 syscall 适配的正式程序链接。newlib 原始头和使用 `#include_next` 的补充头必须分层。各组件配置输入由 `configusing` 与 `ConfigCache` 比较，改变时只重建相应对象目录。

## 使用

在 Linux 开发机的仓库根目录执行：

```sh
SRC_PACKAGES='gcc binutils newlib gmp mpfr mpc make nasm mawk grub' make get_srcs
make sdk
make installer-image
```

`make get_srcs` 校验归档哈希，建立可编辑的源码目录和原始 Git 基线，再应用仓库补丁；已准备的源码不会被覆盖。`make sdk` 调用 `build-from-src.sh`，默认 4 个编译任务，可设 `SDK_JOBS=8` 等正整数。`installer-image` 也依赖 `sdk`，所以从已准备的源码直接运行最后一条命令同样可行。

| 阶段 | 构建身份和产物 | 仓库内位置 |
| --- | --- | --- |
| 宿主交叉工具 | Linux 上运行、产生 `x86_64-elf` 的 binutils 和 GCC C/C++ | `target/build/sdk/host/` |
| osx64 运行库 | 项目 newlib、`crt0/crti/crtn`、syscall 适配；交叉 GCC 生成目标 libgcc/libstdc++ | `target/build/sdk/sysroot/usr/` 和宿主交叉工具的目标库目录 |
| 目标依赖 | 静态 GMP → MPFR → MPC | `target/build/sdk/target-deps/` |
| 原生工具 | osx64 上运行的 binutils、GNU Make、NASM、mawk | `target/build/sdk/package/` |
| 原生编译器 | osx64 上运行的 GCC、G++、cc1、cc1plus，编入最终前缀 `/opt/osx64-sdk/v2` | `target/build/sdk/package/` |
| 发布 | 校验候选树后复制为安装树 | `sdk/root/opt/osx64-sdk/v2/` |

原生 SDK 的 `sysroot/usr/lib` 包含 newlib、libgcc、libstdc++、启动对象和 syscall 适配。`install-specs.sh` 为最终 GCC 安装默认链接规则，所以目标机直接调用 `gcc`/`g++` 时会使用本系统启动对象和库；不需要应用程序手工拼链接命令。宿主交叉 GCC 仅是构建工具，不打包进安装镜像。`usr/newlib/include` 中使用 `#include_next` 的补充头与原始 newlib 头分开存放，避免覆盖后找不到下一层。

每个组件的 configure 输入写入 `target/build/sdk/config-<组件>/configusing`，与上次成功的 `ConfigCache` 比较。参数、交叉编译器或目标头变化时只重建受影响的组件；普通源码修改仍由组件 Makefile 增量跟踪。`sdk-input-key.sh` 还记录源码工作树、构建脚本、宿主工具和运行库的状态；输入未变且发布树存在时，重复执行 `make sdk` 会直接返回。候选树在安装前重建，只有全部工具和运行库通过检查后才发布到 `sdk/root`。先前发布的树在组件构建失败时保持不动。

Linux 与 osx64 两个入口共用 `toolchain/native/sdk-profile.sh` 中的目标 ABI 编译参数、binutils/GCC 功能开关及无调试段策略。`--build`、`--host`、编译种子、sysroot 和安装前缀按入口分别设置：Linux 交叉构建发布 v2，osx64 自编发布 v3。GMP 在两边都禁用汇编，以免目标机构建依赖 m4。SDK 默认不传 `-g`；安装 GCC 前先精简 `cc1`、`cc1plus`，发布前再精简候选树中的所有 ELF 文件和静态库，并拒绝残留的 `.debug_*` 段。内核和普通用户程序的调试选项由主 Makefile 独立管理。

这条入口负责**开发机交叉构建**。开发机可用 `make target-source-bundle` 把仓库、准备好的源码及 GRUB 预生成 C 文件装成未压缩 tar；8570p 上的独立入口为 `make target-sdk`、`make target-grub` 和 `make target-stage`，详见[第三阶段](../../docs/install/03-build-on-target.md)。GRUB 的目标机编译入口已接入 `target-sdk`；真机完整运行和[第四阶段](../../docs/install/04-install-target-build.md)的安装仍需验收。
