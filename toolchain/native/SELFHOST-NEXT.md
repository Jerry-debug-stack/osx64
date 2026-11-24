# 在 osx64 上继续构建 binutils 与运行库

这是一份供下一轮 **QEMU/KVM、临时数据盘** 实验使用的操作记录。现有目标机 GCC 16.2.0 已在 QEMU 中完成 `all-gcc`：生成了 `xgcc`、C/C++ 编译器和 x86-64 后端，并分别编出了 C/C++ 对象文件。下面的 binutils 与运行库步骤**尚未在 osx64 上跑通**；命令来自本项目现有配置和源码的 Makefile，遇到失败时保留日志，不要把实验产物直接覆盖到当前 SDK。

## 现有材料与构建边界

| 项目 | 现有位置/状态 |
| --- | --- |
| 目标机 SDK | `/opt/osx64-sdk/v2`；QEMU 实验盘中以 `/mnt/sdk` 提供，含原有 `as`、`ld`、`ar`、`ranlib`、newlib 和 GCC |
| GCC 16.2.0 源码及已完成的构建 | QEMU 实验盘 `/mnt/gcc-src`、`/mnt/build`；其 configure 前缀为 `/mnt/out` |
| binutils 2.47 源码 | 开发机 `../toolchain-src/src/binutils-2.47/`；**尚需复制到实验盘**，下面称 `/mnt/binutils-src` |
| newlib 4.6.0 的 osx64 裁剪源码 | 仓库 `toolchain/newlib/src-4.6.0/`；**尚需复制到实验盘**，下面称 `/mnt/newlib-src` |
| libc 的 osx64 接口 | `usr/newlib/{crt0.S,crti.S,crtn.S,syscalls.c}`、`usr/pub/sysapi.asm`；不属于上游 newlib 的安装产物 |

已成功的 GCC 构建使用 `--disable-bootstrap`，因此不是三阶段比较。现有 `all-gcc` 也没有重编 `libgcc`、`libstdc++` 或 binutils。当前 SDK 的 `libstdc++.a`/`libsupc++.a` 是宿主交叉构建后随 v2 包安装的；`libgcc.a` 同样是既有包的一部分。

开始前保留原始镜像，为实验另建 QEMU overlay。给构建盘留至少数 GiB 空闲空间；若现有 6 GiB 盘空间不足，再加一块临时盘。以下假定源码和构建目录可写，`/mnt/selfhost` 在临时盘上。`make -j2` 与本次 GCC 实验一致，可在确认内存和 I/O 后调整。

### 每次启动实验系统后的环境

```sh
mount /dev/sdb1 /mnt
mkdir -p /opt/osx64-sdk
ln -s /mnt/sdk /opt/osx64-sdk/v2
cp /mnt/dash /bin/sh
export PATH=/mnt/bin:/mnt/sdk/bin:/run/os/bin:/bin:/usr/bin
export SHELL=/mnt/dash CONFIG_SHELL=/mnt/dash
export CFLAGS='-O1 -g0 -mstackrealign -fno-stack-protector -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
export CXXFLAGS="$CFLAGS"
```

`/bin/sh` 这一步只适用于**可丢弃的 QEMU 启动盘覆盖层**：GCC 构建曾因系统简易 shell 解析不了 configure/工具脚本而失败。不要为了这份实验在 8570p 的现用系统上直接覆盖 `/bin/sh`。`/mnt/bin` 是本次 GCC 实验盘上的辅助命令目录；如果换了数据盘，先确认 `make`、`sed`、`awk`、`grep`、`ar`、`ranlib`、`m4` 等构建工具是否齐全。发布版源码通常带生成文件，但若 Makefile 要求重生语法文件，还需提供 Bison/Flex。

## 0. 先把刚编出的 GCC 安装到实验前缀

`/mnt/build/gcc/xgcc` 已经过 C/C++ 编译测试。要用它编后续工具，先尝试将其安装到配置时选定的 `/mnt/out`，再确认编译器的内建路径。**`install-gcc` 尚未在目标机测试。**

```sh
/mnt/sdk/bin/make -C /mnt/build LANGUAGES='c c++' install-gcc \
  > /mnt/install-gcc.log 2>&1
test -x /mnt/out/bin/gcc
/mnt/out/bin/gcc -print-search-dirs
/mnt/out/bin/gcc -print-file-name=libgcc.a
```

若安装步骤失败，先看 `/mnt/install-gcc.log`；可暂用原 SDK 的 `/mnt/sdk/bin/gcc` 做 binutils 首轮构建，但那不能证明 binutils 是由新 GCC 编出的。`/mnt/out` 是实验前缀，不是现用 `/opt/osx64-sdk/v2`。
本次临时构建的 configure 未关 gcov，成功续编时通过 `LANGUAGES='c c++'` 跳过了它；若从头配置 GCC，应按 [`build-sdk.sh`](build-sdk.sh) 加 `--disable-gcov`，避免因尚无 `ftw/nftw` 而卡在 `gcov-tool`。

## 1. 编译 GNU as、ld 和配套 binutils

先把开发机上的 **完整** `binutils-2.47` 源码树放到实验盘 `/mnt/binutils-src`。在源码树外建构建目录。明确指定三种 machine triplet，避免目标机上 `config.guess` 把 osx64 误认作别的系统。

```sh
export CC=/mnt/out/bin/gcc CXX=/mnt/out/bin/g++
export AR=/mnt/sdk/bin/ar RANLIB=/mnt/sdk/bin/ranlib
mkdir -p /mnt/selfhost/binutils-build
cd /mnt/selfhost/binutils-build
/mnt/dash /mnt/binutils-src/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/mnt/selfhost/binutils-out \
  --with-sysroot=/opt/osx64-sdk/v2/sysroot \
  --disable-nls --disable-gprofng --enable-gold=no \
  --disable-werror --disable-shared --enable-static --without-zstd \
  > /mnt/selfhost/binutils-configure.log 2>&1
/mnt/sdk/bin/make -j2 all-gas all-ld all-binutils \
  > /mnt/selfhost/binutils-build.log 2>&1
/mnt/sdk/bin/make install-gas install-ld install-binutils \
  > /mnt/selfhost/binutils-install.log 2>&1
```

这些 `all-*`/`install-*` 目标在 binutils 2.47 顶层 Makefile 中存在。它们也会构建所需的 BFD、opcodes、libiberty 等依赖；不要求先重编整个 GDB。配置或构建失败时，先看日志中的**第一条**错误，不要把旧 `as/ld` 移走。

最小验收应同时覆盖汇编、可重定位链接，以及 GCC 是否真的选用了新工具：

```sh
cat > /mnt/selfhost/probe.s <<'EOF'
.globl probe
probe:
    mov $7, %eax
    ret
EOF
/mnt/selfhost/binutils-out/bin/as -o /mnt/selfhost/probe.o /mnt/selfhost/probe.s
/mnt/selfhost/binutils-out/bin/ld -m elf_x86_64 -r \
  -o /mnt/selfhost/probe-reloc.o /mnt/selfhost/probe.o
/mnt/selfhost/binutils-out/bin/readelf -h /mnt/selfhost/probe-reloc.o
/mnt/out/bin/gcc -v -B/mnt/selfhost/binutils-out/bin/ \
  -c /mnt/selfhost/probe.s -o /mnt/selfhost/probe-gcc.o \
  > /mnt/selfhost/probe-gcc.log 2>&1
cat > /mnt/selfhost/probe.c <<'EOF'
#include <stdio.h>
int main(void) { puts("BINUTILS_OK"); return 0; }
EOF
/mnt/sdk/bin/gcc -v -B/mnt/selfhost/binutils-out/bin/ \
  -mstackrealign -fno-stack-protector \
  /mnt/selfhost/probe.c -o /mnt/selfhost/probe \
  > /mnt/selfhost/probe-link.log 2>&1
/mnt/selfhost/probe
```

在两个日志中确认 `as`/`ld` 来自新目录，程序应打印 `BINUTILS_OK`。链接测试先用带齐现有运行库的旧 SDK GCC；第 0 步安装的 GCC 还没有重建 `libgcc`。上面的 `probe.s` 没有 osx64 启动代码，**不能直接作为用户程序运行**。只有完成这些检查后，才考虑将 binutils 放进新 SDK 版本。

## 2. 重编 `libgcc`

`libgcc` 是 GCC 的低层运行库，不是 newlib。先在已经完成 `all-gcc` 的 GCC 构建树继续：

```sh
/mnt/sdk/bin/make -C /mnt/build -j2 all-target-libgcc \
  > /mnt/selfhost/libgcc-build.log 2>&1
/mnt/sdk/bin/make -C /mnt/build install-target-libgcc \
  > /mnt/selfhost/libgcc-install.log 2>&1
```

该构建树的安装前缀是临时的 `/mnt/out`。运行 `find /mnt/out -name libgcc.a -o -name crtbegin.o -o -name crtend.o`，再核对 `/mnt/out/bin/gcc -print-file-name=libgcc.a`；configure 可能把 triplet 规范化，故不要预设库目录的精确拼写。`all-target-libgcc`/`install-target-libgcc` 是 GCC 16.2 顶层目标，但**本轮未执行**。如果目标机构建因系统头或汇编器失败，保留原 SDK 的 `libgcc.a`，先处理具体错误。

## 3. 重编 newlib：先得到 `libc.a`、`libm.a`

把仓库中的裁剪源码放到 `/mnt/newlib-src`。以下命令对应 [`toolchain/newlib/build.sh`](../newlib/build.sh) 的核心配置；用目标机 GCC、as、ar 试编到独立前缀：

```sh
export CC_FOR_TARGET=/mnt/out/bin/gcc
export AR_FOR_TARGET=/mnt/selfhost/binutils-out/bin/ar
export AS_FOR_TARGET=/mnt/selfhost/binutils-out/bin/as
export LD_FOR_TARGET=/mnt/selfhost/binutils-out/bin/ld
export RANLIB_FOR_TARGET=/mnt/selfhost/binutils-out/bin/ranlib
export CFLAGS_FOR_TARGET='-O1 -g0 -fno-stack-protector -mstackrealign'
mkdir -p /mnt/selfhost/newlib-build
cd /mnt/selfhost/newlib-build
/mnt/dash /mnt/newlib-src/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/mnt/selfhost/newlib-out \
  --disable-newlib-supplied-syscalls --disable-multilib \
  --disable-newlib-multithread --disable-libgloss \
  --enable-newlib-io-float --enable-newlib-io-c99-formats \
  --enable-newlib-io-long-long \
  > /mnt/selfhost/newlib-configure.log 2>&1
/mnt/sdk/bin/make -j2 all-target-newlib \
  > /mnt/selfhost/newlib-build.log 2>&1
/mnt/sdk/bin/make install-target-newlib \
  > /mnt/selfhost/newlib-install.log 2>&1
```

这一阶段的产物**还不是可直接替换的完整 osx64 libc**。当前主线构建还会单独编译并链接 `crt0.o`、`crti.o`、`crtn.o`、`syscalls.o` 和 `sysapi.o`；它还将选定的 `fnmatch/glob/regex` 对象并入 `libc.a`，并安装 osx64 的补充头文件。若要发布新运行库，需将这些步骤从 [`toolchain/newlib/build.sh`](../newlib/build.sh) 和 [`makefile`](../../makefile) 一并移植到目标机，再对照旧 SDK 的文件清单测试新包。不要仅复制上面的 `libc.a` 覆盖现用版本。

## 4. 重编 C++ 静态运行库

`libstdc++.a`/`libsupc++.a` 与 C++ 头文件来自 GCC 源树的 `libstdc++-v3`，并非 newlib。首轮可在同一个 GCC 构建树试：

```sh
/mnt/sdk/bin/make -C /mnt/build -j2 all-target-libstdc++-v3 \
  > /mnt/selfhost/libstdcxx-build.log 2>&1
/mnt/sdk/bin/make -C /mnt/build install-target-libstdc++-v3 \
  > /mnt/selfhost/libstdcxx-install.log 2>&1
```

这仍会按**原 GCC configure 时的 sysroot**寻找头文件和库，不会自动使用第 3 步刚编出的 newlib。若目标是完全重建且互相匹配的运行库栈，应先在独立 sysroot 中安装、验证新 newlib，再用该 sysroot **新建 GCC 构建目录**，依次构建 `all-gcc`、`all-target-libgcc`、`all-target-libstdc++-v3`。当前 SDK 的选项见 [`build-sdk.sh`](build-sdk.sh)：单线程、静态链接、禁用 TLS、预编译头及若干尚不支持的库。不要直接打开这些选项来“补齐”运行库。

## 验收与版本发布

1. 检查编译器实际搜索路径：`gcc -v`、`gcc -print-search-dirs`、`gcc -print-file-name=libgcc.a`；C++ 再查 `libstdc++.a`。确认没有悄悄拾取旧 SDK 的对应文件。
2. 分别用新工具编译、汇编、链接并**运行** C/C++ 小程序；再用含 `printf`、`malloc`、文件 I/O 和 C++ `std::vector` 的程序验证运行库。运行前检查 `readelf -h` 为 x86-64 ELF。
3. 对 libgcc/newlib/C++ 每一层保留 configure/build/install 日志和产物清单。当前这份指导的第 0–4 步都是待验证实验，成功一层再继续下一层。
4. 形成新 SDK 时使用新版本目录，例如 `/opt/osx64-sdk/v3`。GCC 把 `--prefix` 和 sysroot 写进程序；**不能**把按 `/mnt/out` 或 `/opt/osx64-sdk/v2` 配置的 GCC 简单移动到 v3。用最终前缀重新配置 GCC，先独立安装、测试，最后才切换 `/opt/osx64-sdk/current`。

本轮 GCC 的有效编译时间约 90 分钟（KVM、4 vCPU、`make -j2`，多次续编累计）；binutils 和运行库尚无 osx64 实测耗时，不在这里给出伪精确估计。
