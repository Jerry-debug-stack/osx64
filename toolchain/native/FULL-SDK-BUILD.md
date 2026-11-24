# 在 osx64 上从源码重建原生 SDK

目标是利用已安装的 v2 SDK 作为**种子**，在 osx64 上重新编译并组装一套含 GCC C/C++、GNU binutils、newlib、libgcc、libstdc++、GNU Make 和 NASM 的 SDK。GMP/MPFR/MPC 是 GCC 的构建依赖；dash 是当前 Autoconf 构建所需的 shell。没有现成 C++ 编译器时无法直接从源码编 GCC，因此这里的“全量”指整套 SDK 组件由目标机重编，而不是从空机器引导。

本指南供你稍后在 **QEMU/KVM 的临时数据盘**自行实验。我只验证过目标机上的 GCC 16.2.0 `all-gcc`（C/C++ 前端及 x86-64 后端）和用新 `xgcc` 编译 C/C++ 对象；`install-gcc`、binutils、运行库及完整发布流程**尚未跑通**。命令按现有源码和构建选项整理，某一步失败时应保留日志并处理具体缺口，不要直接覆盖现用 SDK。

## 现有材料与构建边界

| 项目 | 现有位置/状态 |
| --- | --- |
| 目标机 SDK | `/opt/osx64-sdk/v2`；QEMU 实验盘中以 `/mnt/sdk` 提供，含原有 `as`、`ld`、`ar`、`ranlib`、newlib 和 GCC |
| 构建用 dash 二进制 | 开发机 `../toolchain-src/work/dash-target-build/src/dash` 已有目标机版本；先放在实验盘 `/mnt/dash`，待第 6 步再由源码重编 |
| GCC 16.2.0 源码 | 开发机 `../toolchain-src/src/gcc-clean/`；复制干净源码到实验盘 `/mnt/gcc-src`。旧 QEMU 实验副本有诊断修改，不应用作全量构建源 |
| binutils 2.47 源码 | 开发机 `../toolchain-src/src/binutils-2.47/`；复制到 `/mnt/binutils-src` |
| newlib 4.6.0 的 osx64 裁剪源码 | 仓库 `toolchain/newlib/src-4.6.0/`；**尚需复制到实验盘**，下面称 `/mnt/newlib-src` |
| GCC 构建依赖 | 开发机 `../toolchain-src/target-{gmp,mpfr,mpc}/` 中已有目标机库；种子副本放在 `/mnt/deps/{gmp,mpfr,mpc}`。对应源码在 `../toolchain-src/src/` |
| Make、NASM、dash 源码 | 开发机 `../toolchain-src/src/{make-4.4.1,nasm-3.02,dash-0.5.12}/`；复制到实验盘后再试编 |
| libc 的 osx64 接口 | `usr/newlib/{crt0.S,crti.S,crtn.S,syscalls.c}`、`usr/pub/sysapi.asm`；不属于上游 newlib 的安装产物 |
| osx64 源码 | 把本仓库复制到实验盘 `/mnt/osx64-src`；生成 `abi.inc`、编 syscall 适配和启动对象需要它 |

完整源码清单及校验和在 `../toolchain-src/MANIFEST.md`。复制时保留源码目录结构和符号链接。当前 SDK 的 `libstdc++.a`/`libsupc++.a` 是宿主交叉构建后随 v2 包安装的；`libgcc.a` 同样是既有包的一部分。

开始前保留原始镜像，为实验另建 QEMU overlay。整套源码、多个构建目录和安装树会超过前次 6 GiB 实验盘的余量；准备更大的临时盘，先检查空闲空间。以下假定源码、`/mnt/build`、`/mnt/out` 和 `/mnt/selfhost` 都在可写临时盘上，且 `/mnt/build` 是**新建空目录**。`make -j2` 与本次 GCC 实验一致，可在确认内存和 I/O 后调整。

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

`/bin/sh` 这一步只适用于**可丢弃的 QEMU 启动盘覆盖层**：GCC 构建曾因系统简易 shell 解析不了 configure/工具脚本而失败。不要为了这份实验在 8570p 的现用系统上直接覆盖 `/bin/sh`。`/mnt/bin` 是前次实验盘上的辅助命令目录；如果换了数据盘，先确认 `make`、`sed`、`awk`、`grep`、`ar`、`ranlib`、`m4` 等构建工具是否齐全。发布版源码通常带生成文件，但若 Makefile 要求重生语法文件，还需提供 Bison/Flex。

## 1. 从干净源码编译 GCC（第一代）

种子 v2 提供 C++ 编译器、旧 binutils、newlib 及 GMP/MPFR/MPC。下面在**空的** `/mnt/build` 配置 GCC，保留与仓库 `build-sdk.sh` 相同的精简选项。前次 QEMU 成功构建的配置未关闭 gcov，因此需要在 Make 命令中绕开它；干净构建直接用 `--disable-gcov`。

```sh
export CC=/mnt/sdk/bin/gcc CXX=/mnt/sdk/bin/g++
mkdir -p /mnt/build
cd /mnt/build
/mnt/dash /mnt/gcc-src/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/mnt/out --with-sysroot=/opt/osx64-sdk/v2/sysroot \
  --with-native-system-header-dir=/usr/include \
  --with-gmp=/mnt/deps/gmp --with-mpfr=/mnt/deps/mpfr --with-mpc=/mnt/deps/mpc \
  --with-newlib --enable-languages=c,c++ --enable-threads=single \
  --disable-bootstrap --disable-gcov --disable-shared --enable-static \
  --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-libatomic --disable-libstdcxx-threads --disable-libstdcxx-time \
  --disable-libstdcxx-pch --disable-libstdcxx-debug \
  --disable-libstdcxx-parallel --disable-tls --disable-lto \
  --disable-plugin --disable-multilib --disable-libgloss \
  --without-isl --without-zstd > /mnt/gcc-configure.log 2>&1
/mnt/sdk/bin/make -j2 all-gcc > /mnt/gcc-build.log 2>&1
/mnt/sdk/bin/make -j2 all-target-libgcc > /mnt/libgcc-build.log 2>&1
/mnt/sdk/bin/make install-gcc install-target-libgcc \
  > /mnt/gcc-install.log 2>&1
test -x /mnt/out/bin/gcc
/mnt/out/bin/gcc -print-search-dirs
/mnt/out/bin/gcc -print-file-name=libgcc.a
printf 'int f(void) { return 42; }\n' > /mnt/gcc-probe.c
printf 'template<class T> T twice(T v) { return v+v; } int f() { return twice(21); }\n' > /mnt/gcc-probe.cc
/mnt/out/bin/gcc -c /mnt/gcc-probe.c -o /mnt/gcc-probe-c.o
/mnt/out/bin/g++ -c /mnt/gcc-probe.cc -o /mnt/gcc-probe-cxx.o
test -s /mnt/gcc-probe-c.o
test -s /mnt/gcc-probe-cxx.o
```

`all-gcc` 和新 `xgcc` 编译 C/C++ 对象已在 QEMU 验证；这份**干净重编**命令、`all-target-libgcc` 及安装目标还未验证。每步只有成功才继续；第一次错误看对应日志，而不是只看末尾的 `make Error 2`。`/mnt/out` 是实验前缀，不是现用 `/opt/osx64-sdk/v2`。如果 `libgcc` 暂时失败，可以先用种子编译器试 binutils，但那一轮不能算新 GCC 的自举。

## 2. 编译 GNU as、ld 和配套 binutils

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

在两个日志中确认 `as`/`ld` 来自新目录，程序应打印 `BINUTILS_OK`。链接测试先用带齐现有运行库的旧 SDK GCC，以单独定位新 binutils 的问题；随后再用第 1 步的新 GCC 重复一次。上面的 `probe.s` 没有 osx64 启动代码，**不能直接作为用户程序运行**。

## 3. 可选：从源码重编 GMP/MPFR/MPC

它们是运行 GCC 编译器所需的数学库，但不是当前 SDK 对用户程序公开的运行库。第 1 步先使用现成的目标机静态库，以便把 GCC 本体跑通。如果希望 v3 的这些依赖也在 osx64 上由源码编出，把开发机 `../toolchain-src/src/{gmp-6.3.0,mpfr-4.2.1,mpc-1.3.1}` 分别复制为 `/mnt/{gmp,mpfr,mpc}-src`，依 GMP → MPFR → MPC 顺序试编；以下均**未在目标机执行**。

```sh
export CC='/mnt/out/bin/gcc -B/mnt/selfhost/binutils-out/bin/'
export CXX='/mnt/out/bin/g++ -B/mnt/selfhost/binutils-out/bin/'
mkdir -p /mnt/selfhost/gmp-build /mnt/selfhost/mpfr-build /mnt/selfhost/mpc-build
cd /mnt/selfhost/gmp-build
/mnt/dash /mnt/gmp-src/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/deps/gmp --disable-shared --enable-static \
  > /mnt/selfhost/gmp-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/gmp-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/gmp-install.log 2>&1
cd /mnt/selfhost/mpfr-build
/mnt/dash /mnt/mpfr-src/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/deps/mpfr --with-gmp=/mnt/selfhost/deps/gmp \
  --disable-shared --enable-static > /mnt/selfhost/mpfr-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/mpfr-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/mpfr-install.log 2>&1
cd /mnt/selfhost/mpc-build
/mnt/dash /mnt/mpc-src/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/deps/mpc --with-gmp=/mnt/selfhost/deps/gmp \
  --with-mpfr=/mnt/selfhost/deps/mpfr --disable-shared --enable-static \
  > /mnt/selfhost/mpc-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/mpc-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/mpc-install.log 2>&1
```

检查三个前缀中的 `include/` 和 `lib/*.a`。第 1 步的 GCC 已经链接了旧依赖；要让最终 GCC 使用这些新库，必须在**新的构建目录**重新 configure 并改 `--with-gmp/--with-mpfr/--with-mpc`。如果本节失败，可以继续使用原先 `/mnt/deps`，并在产物清单中注明。

## 4. 重编 newlib：先得到 `libc.a`、`libm.a`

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

## 5. 重编 C++ 静态运行库

`libstdc++.a`/`libsupc++.a` 与 C++ 头文件来自 GCC 源树的 `libstdc++-v3`，并非 newlib。首轮可在同一个 GCC 构建树试：

```sh
/mnt/sdk/bin/make -C /mnt/build -j2 all-target-libstdc++-v3 \
  > /mnt/selfhost/libstdcxx-build.log 2>&1
/mnt/sdk/bin/make -C /mnt/build install-target-libstdc++-v3 \
  > /mnt/selfhost/libstdcxx-install.log 2>&1
```

这仍会按**原 GCC configure 时的 sysroot**寻找头文件和库，不会自动使用第 4 步刚编出的 newlib。若目标是完全重建且互相匹配的运行库栈，应先在独立 sysroot 中安装、验证新 newlib，再用该 sysroot **新建 GCC 构建目录**，依次构建 `all-gcc`、`all-target-libgcc`、`all-target-libstdc++-v3`。当前 SDK 的选项见 [`build-sdk.sh`](build-sdk.sh)：单线程、静态链接、禁用 TLS、预编译头及若干尚不支持的库。不要直接打开这些选项来“补齐”运行库。

## 6. 构建 GNU Make、NASM 与构建用 shell

SDK 还包含 `make` 和 `nasm`；Autoconf 构建目前依赖 dash。把开发机 `../toolchain-src/src/{make-4.4.1,nasm-3.02,dash-0.5.12}` 分别复制为 `/mnt/{make,nasm,dash}-src`。下面仍在独立前缀中试编；完成后分别运行 `make --version`、`nasm -v` 和一个 dash 脚本。**这三种工具尚未用本轮新 GCC 在 osx64 上重编。**

```sh
export CC=/mnt/out/bin/gcc CXX=/mnt/out/bin/g++
mkdir -p /mnt/selfhost/make-build /mnt/selfhost/nasm-build
mkdir -p /mnt/selfhost/dash-build
cd /mnt/selfhost/make-build
/mnt/dash /mnt/make-src/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/tools-out --disable-nls \
  > /mnt/selfhost/make-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/make-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/make-install.log 2>&1
cd /mnt/selfhost/nasm-build
/mnt/dash /mnt/nasm-src/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/tools-out \
  > /mnt/selfhost/nasm-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/nasm-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/nasm-install.log 2>&1
cd /mnt/selfhost/dash-build
/mnt/dash /mnt/dash-src/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/mnt/selfhost/tools-out \
  > /mnt/selfhost/dash-configure.log 2>&1
/mnt/sdk/bin/make -j2 > /mnt/selfhost/dash-build.log 2>&1
/mnt/sdk/bin/make install > /mnt/selfhost/dash-install.log 2>&1
```

这里使用旧 `make` 驱动构建是正常的：新 `make` 成功后再用它重新执行一次小型 Makefile。dash 可以放进 SDK，但 Autoconf 脚本中的 `#!/bin/sh` 仍取决于 OS 的 `/bin/sh`；把 dash 安装进 SDK 本身不会改变这一点。

## 7. 组装并按最终前缀重建 v3

第 1–6 步的安装前缀分散在 `/mnt/out` 和 `/mnt/selfhost/*-out`，适合验证，**不能直接把 GCC 目录改名当作 v3**。现有 SDK 的稳定布局在 [`README.md`](README.md)：编译器、binutils 和工具在 `bin/`，GCC 内建头及 `libgcc.a` 在 `lib/gcc/`，newlib 头、静态库、启动对象和 syscall 适配在 `sysroot/usr/`，C++ 头与静态库也须包含。

在一个新的 QEMU 覆盖层中，先在数据盘建立 v3 的实际目录；只在**实验系统**把最终绝对路径映射到它：

```sh
mkdir -p /mnt/sdk-v3/sysroot/usr/include /mnt/sdk-v3/sysroot/usr/lib
mkdir -p /opt/osx64-sdk
ln -s /mnt/sdk-v3 /opt/osx64-sdk/v3
```

先用**新的构建目录**把 binutils 重配为最终前缀；试验前缀中的 `ld` 可能含有旧路径，不能直接改名搬过来：

```sh
export CC=/mnt/out/bin/gcc CXX=/mnt/out/bin/g++
mkdir -p /mnt/selfhost/binutils-v3-build
cd /mnt/selfhost/binutils-v3-build
/mnt/dash /mnt/binutils-src/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/opt/osx64-sdk/v3 \
  --with-sysroot=/opt/osx64-sdk/v3/sysroot \
  --disable-nls --disable-gprofng --enable-gold=no \
  --disable-werror --disable-shared --enable-static --without-zstd \
  > /mnt/selfhost/binutils-v3-configure.log 2>&1
/mnt/sdk/bin/make -j2 all-gas all-ld all-binutils \
  > /mnt/selfhost/binutils-v3-build.log 2>&1
/mnt/sdk/bin/make install-gas install-ld install-binutils \
  > /mnt/selfhost/binutils-v3-install.log 2>&1
```

Make、NASM、dash 也在新的构建目录重复第 6 步，把 `--prefix` 改成 `/opt/osx64-sdk/v3`，以免复制带旧前缀的文件。接着将第 4 步 newlib 的头、`libc.a`、`libm.a` 与 osx64 专用头/对象安装进 `/mnt/sdk-v3/sysroot/usr/`。这里**不能只复制 newlib 的两个 archive**：

- 按 [`toolchain/newlib/build.sh`](../newlib/build.sh) 的选定 POSIX 对象循环补齐 `libc.a`，并安装 `usr/newlib/include/` 的兼容头。
- 用目标机 GCC/NASM 重编 `usr/newlib/crt0.S`、`crti.S`、`crtn.S`、`syscalls.c` 和 `usr/pub/sysapi.asm`。后者依赖由 `host/gen_abi_asm.c` 生成的 `abi.inc`；相应编译选项和链接顺序以仓库 [`makefile`](../../makefile) 的 `NEWLIB_*`/ `newlib_program` 规则为准。
- 保留 `sysroot/lib -> usr/lib` 和其他 SDK 内部必要链接；先用 `gcc -v`、`gcc -print-search-dirs` 确认旧 v2 没有替新 v3 提供头或库。

适配对象可以先依照当前 Makefile 的编译选项在目标机单独生成；下面要求完整的 `/mnt/osx64-src` 与已经安装到 v3 的 newlib 头文件：

```sh
cd /mnt/osx64-src
mkdir -p /mnt/selfhost/abi
libdir=/mnt/sdk-v3/sysroot/usr/lib
incdir=/mnt/sdk-v3/sysroot/usr/include
gccinc=$(/mnt/out/bin/gcc -print-file-name=include)
/mnt/out/bin/gcc -O2 -std=c11 -o /mnt/selfhost/abi/gen_abi_asm \
  host/gen_abi_asm.c
/mnt/selfhost/abi/gen_abi_asm /mnt/osx64-src /mnt/selfhost/abi/abi.inc
for name in crt0 crti crtn; do
  /mnt/selfhost/tools-out/bin/nasm -f elf64 -g \
    -o "$libdir/$name.o" "usr/newlib/$name.S"
done
/mnt/selfhost/tools-out/bin/nasm -f elf64 -g -I/mnt/selfhost/abi/ \
  -o "$libdir/sysapi.o" usr/pub/sysapi.asm
/mnt/out/bin/gcc -O2 -o "$libdir/syscalls.o" \
  -nostdinc -isystem "$incdir" -isystem "$gccinc" \
  -Iusr/newlib/include -Iusr/include -D__osx64__ \
  -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
  -mcmodel=large -mno-avx -mmmx -msse -mstackrealign \
  -c usr/newlib/syscalls.c
```

这段命令**尚未在目标机验证**，须再按 [`toolchain/newlib/build.sh`](../newlib/build.sh) 将选定的 POSIX 对象并入 `libc.a`，并核对完整的补充头文件清单。不能因为这五个对象编译成功就认为 sysroot 已完整；在进入下方最终 GCC 构建前，先用 v3 的库和启动对象链接、运行一个 newlib C 程序。

完成 sysroot 后，在**又一个空的 GCC 构建目录**重配最终 GCC。这里的固定前缀是将来目标机上的真实路径，不再是 `/mnt/out`：

```sh
export CC=/mnt/out/bin/gcc CXX=/mnt/out/bin/g++
mkdir -p /mnt/selfhost/gcc-v3-build
cd /mnt/selfhost/gcc-v3-build
/mnt/dash /mnt/gcc-src/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/opt/osx64-sdk/v3 \
  --with-sysroot=/opt/osx64-sdk/v3/sysroot \
  --with-native-system-header-dir=/usr/include \
  --with-as=/opt/osx64-sdk/v3/bin/as \
  --with-ld=/opt/osx64-sdk/v3/bin/ld \
  --with-gmp=/mnt/selfhost/deps/gmp \
  --with-mpfr=/mnt/selfhost/deps/mpfr \
  --with-mpc=/mnt/selfhost/deps/mpc \
  --with-newlib --enable-languages=c,c++ --enable-threads=single \
  --disable-bootstrap --disable-gcov --disable-shared --enable-static \
  --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-libatomic --disable-libstdcxx-threads --disable-libstdcxx-time \
  --disable-libstdcxx-pch --disable-libstdcxx-debug \
  --disable-libstdcxx-parallel --disable-tls --disable-lto \
  --disable-plugin --disable-multilib --disable-libgloss \
  --without-isl --without-zstd \
  > /mnt/selfhost/gcc-v3-configure.log 2>&1
/mnt/sdk/bin/make -j2 all-gcc > /mnt/selfhost/gcc-v3-build.log 2>&1
/mnt/sdk/bin/make -j2 all-target-libgcc \
  > /mnt/selfhost/gcc-v3-libgcc.log 2>&1
/mnt/sdk/bin/make -j2 all-target-libstdc++-v3 \
  > /mnt/selfhost/gcc-v3-libstdcxx.log 2>&1
/mnt/sdk/bin/make install-gcc install-target-libgcc \
  install-target-libstdc++-v3 > /mnt/selfhost/gcc-v3-install.log 2>&1
```

如果第 3 步未重编 GMP/MPFR/MPC，把 `--with-*` 改成原 `/mnt/deps/*`。安装命令尚未在 osx64 验证；先核对它写入的是链接目标 `/mnt/sdk-v3`，而非旧 v2。GCC 对 `--prefix`、sysroot、as 和 ld 的路径有内建记录，切换 `/opt/osx64-sdk/current` 不会自动改写这些路径。最终包在 QEMU 里通过验收后，再把目录整体安装到真实 `/opt/osx64-sdk/v3`。

## 8. 验收与发布门槛

1. 新 SDK 中应有 `gcc`、`g++`、`cc1`、`cc1plus`、`as`、`ld`、`ar`、`ranlib`、`nm`、`objcopy`、`readelf`、`make`、`nasm`、`dash`，以及 `libgcc.a`、`libc.a`、`libm.a`、`libstdc++.a`、`libsupc++.a`、启动对象和 osx64 syscall 适配。逐项检查版本与 ELF 架构。
2. 检查编译器实际搜索路径：`gcc -v`、`gcc -print-search-dirs`、`gcc -print-file-name=libgcc.a`；C++ 再查 `libstdc++.a`。确认没有悄悄拾取旧 SDK 的对应文件，也确认 `as/ld` 来自 v3。
3. 用新工具编译、汇编、链接并**运行** C/C++ 小程序；再用含 `printf`、`malloc`、文件 I/O 和 C++ `std::vector` 的程序验证运行库。运行前检查 `readelf -h` 为 x86-64 ELF。进一步用 v3 编译本项目的用户态程序，尤其是 newlib 程序和 NASM 对象。
4. 对每一层保留 configure/build/install 日志和产物清单。只有当 QEMU 中已使用最终路径 `/opt/osx64-sdk/v3` 跑通这些检查，才考虑在真机上安装并切换 `/opt/osx64-sdk/current`。旧 v2 保留为种子和回退。

本轮 GCC 的有效编译时间约 90 分钟（KVM、4 vCPU、`make -j2`，多次续编累计）；其它组件和最终重编尚无 osx64 实测耗时。严格的 GCC 三阶段产物比较也未执行；本指南完成的是目标机自编 SDK 的路线，不把单次 `all-gcc` 等同于三阶段自举。
