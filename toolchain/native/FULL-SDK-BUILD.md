# 在 osx64 上从源码重建原生 SDK

目标是利用已安装的 v2 SDK 作为**种子**，在 osx64 上重新编译并组装一套含 GCC C/C++、GNU binutils、newlib、libgcc、libstdc++、GNU Make 和 NASM 的 SDK。GMP/MPFR/MPC 是 GCC 的构建依赖；dash 是当前 Autoconf 构建所需的 shell。没有现成 C++ 编译器时无法直接从源码编 GCC，因此这里的“全量”指整套 SDK 组件由目标机重编，而不是从空机器引导。

以下路径和命令面向 **8570p 真机的持久分区**。已有验证只限于 QEMU/KVM 中的 GCC 16.2.0 `all-gcc` 和新 `xgcc` 编译 C/C++ 对象；完整 SDK 自编、安装和真机运行仍待验证。每一阶段保留日志，不覆盖现用 v2。

## 现有材料与构建边界

| 项目 | 现有位置/状态 |
| --- | --- |
| 目标机 SDK | `/opt/osx64-sdk/v2` 是种子，`/opt/osx64-sdk/v3` 是最终独立安装前缀；不要把 v3 做成指向临时目录的符号链接 |
| 构建用 POSIX shell | 本次构建的系统把 dash 0.5.12 安装为 `/bin/sh`；交互 shell 是 `/bin/osh`，不用于 SDK 构建 |
| GCC 16.2.0 源码 | 从本仓库 `make get_srcs` 准备，真机放 `/root/sdk-src/gcc-16.2.0`；不要使用外部含调试插桩的 `src/gcc-16.2.0` |
| binutils 2.47 源码 | 同上，真机放 `/root/sdk-src/binutils-2.47` |
| newlib 4.6.0 osx64 源码 | 从官方包应用仓库补丁，真机放 `/root/sdk-src/newlib-4.6.0.20260123`；主仓库另有裁剪副本供日常交叉构建 |
| GCC 构建依赖 | 开发机 `../toolchain-src/target-{gmp,mpfr,mpc}/` 中已有目标机库；种子副本放在 `/root/sdk-deps/{gmp,mpfr,mpc}`。对应源码在 `../toolchain-src/src/` |
| Make、NASM、dash 源码 | 前两者由 `make get_srcs` 准备；dash 已作为 `/bin/sh` 安装，源码重编属于可选项，需另行提供其源码 |
| libc 的 osx64 接口 | `usr/newlib/{crt0.S,crti.S,crtn.S,syscalls.c}`、`usr/pub/sysapi.asm`；不属于上游 newlib 的安装产物 |
| osx64 源码 | 本仓库放在真机 `/root/osx64-src`；生成 `abi.inc`、编 syscall 适配和启动对象需要它 |

SDK 核心源码的版本、官方 URL、SHA-256 和补丁由 [`sources.tsv`](sources.tsv) 固定；下载目录里其他包的用途见 [`SOURCES.md`](SOURCES.md)。复制源码时保留目录结构、权限和符号链接。v2 内的 `libgcc.a`、`libstdc++.a` 和 `libsupc++.a` 是已有种子产物。

可在开发机运行 `make get_srcs`，把准备好的源码树传到真机的 `/root/sdk-src/`，并把本仓库放到 `/root/osx64-src/`。当前默认用户包已加入流式 `tar`、`xzdec`、支持标准输出的 `gzip` 和 GNU `patch`。目标机拿到归档后可分别执行 `tar -xJf 包名.tar.xz -C /root/sdk-src`、`tar -xzf 包名.tar.gz -C /root/sdk-src`，再在源码目录执行 `patch -p1 < 补丁`。`get_srcs` 本身仍是开发机脚本；真机尚无对应的下载、哈希校验及批量应用补丁流程。源码传输可借助可挂载的盘或已有网络工具。上述工具已在 QEMU 测试，但尚未在 8570p 部署。

确认 `/root` 与 `/opt` 在持久分区并检查剩余空间；完整源码和多份构建树会超过先前 6 GiB QEMU 实验盘。`/root/sdk-build/gcc-stage1` 等构建目录应为空目录。`/root/sdk-deps/{gmp,mpfr,mpc}` 需先放入目标机可用的**头文件与静态库**，不是仅放源码；若它们未随 v2 安装，可从开发机现有 `target-{gmp,mpfr,mpc}` 产物传入。`make -j2` 是前次实验值，可按真机内存与 I/O 调整。

### 真机环境

```sh
test -x /opt/osx64-sdk/v2/bin/g++
test -d /root/sdk-src/gcc-16.2.0
test -d /root/sdk-deps/gmp
export PATH=/opt/osx64-sdk/v2/bin:/usr/local/bin:/run/os/bin:/bin:/usr/bin
export SHELL=/bin/sh CONFIG_SHELL=/bin/sh
test -x /bin/sh
/bin/sh -c 'case ok in ok) echo sh-ready;; esac'
export CFLAGS='-O1 -g0 -mstackrealign -fno-stack-protector -D_GNU_SOURCE -D_POSIX_C_SOURCE=200809L'
export CXXFLAGS="$CFLAGS"
```

当前系统把 dash 安装为 `/bin/sh`，交互 shell 是 `/bin/osh`。开始前逐一确认 `make`、`sed`、`awk`、`grep`、`ar`、`ranlib`、`m4` 可用。主机上下载的 m4 等包并不等于真机已安装相应命令；缺工具就先补种子环境。发布版源码通常带生成文件，但若 Makefile 要求重新生成语法文件，还需 Bison/Flex。

## 1. 从干净源码编译 GCC（第一代）

种子 v2 提供 C++ 编译器、旧 binutils、newlib 及 GMP/MPFR/MPC。下面在**空的** `/root/sdk-build/gcc-stage1` 配置 GCC，保留与仓库 `build-sdk.sh` 相同的精简选项。前次 QEMU 成功构建的配置未关闭 gcov，因此需要在 Make 命令中绕开它；干净构建直接用 `--disable-gcov`。

```sh
export CC=/opt/osx64-sdk/v2/bin/gcc CXX=/opt/osx64-sdk/v2/bin/g++
mkdir -p /root/sdk-build/gcc-stage1
cd /root/sdk-build/gcc-stage1
/bin/sh /root/sdk-src/gcc-16.2.0/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/root/sdk-stage1 --with-sysroot=/opt/osx64-sdk/v2/sysroot \
  --with-native-system-header-dir=/usr/include \
  --with-gmp=/root/sdk-deps/gmp --with-mpfr=/root/sdk-deps/mpfr --with-mpc=/root/sdk-deps/mpc \
  --with-newlib --enable-languages=c,c++ --enable-threads=single \
  --disable-bootstrap --disable-gcov --disable-shared --enable-static \
  --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-libatomic --disable-libstdcxx-threads --disable-libstdcxx-time \
  --disable-libstdcxx-pch --disable-libstdcxx-debug \
  --disable-libstdcxx-parallel --disable-tls --disable-lto \
  --disable-plugin --disable-multilib --disable-libgloss \
  --without-isl --without-zstd > /root/sdk-build/gcc-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-gcc > /root/sdk-build/gcc-build.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-target-libgcc > /root/sdk-build/libgcc-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install-gcc install-target-libgcc \
  > /root/sdk-build/gcc-install.log 2>&1
test -x /root/sdk-stage1/bin/gcc
/root/sdk-stage1/bin/gcc -print-search-dirs
/root/sdk-stage1/bin/gcc -print-file-name=libgcc.a
printf 'int f(void) { return 42; }\n' > /root/sdk-build/gcc-probe.c
printf 'template<class T> T twice(T v) { return v+v; } int f() { return twice(21); }\n' > /root/sdk-build/gcc-probe.cc
/root/sdk-stage1/bin/gcc -c /root/sdk-build/gcc-probe.c -o /root/sdk-build/gcc-probe-c.o
/root/sdk-stage1/bin/g++ -c /root/sdk-build/gcc-probe.cc -o /root/sdk-build/gcc-probe-cxx.o
test -s /root/sdk-build/gcc-probe-c.o
test -s /root/sdk-build/gcc-probe-cxx.o
```

`all-gcc` 和新 `xgcc` 编译 C/C++ 对象已在 QEMU 验证；这份**干净重编**命令、`all-target-libgcc` 及安装目标还未验证。每步只有成功才继续；第一次错误看对应日志，而不是只看末尾的 `make Error 2`。`/root/sdk-stage1` 是实验前缀，不是现用 `/opt/osx64-sdk/v2`。如果 `libgcc` 暂时失败，可以先用种子编译器试 binutils，但那一轮不能算新 GCC 的自举。

## 2. 编译 GNU as、ld 和配套 binutils

使用已传到真机的完整 `binutils-2.47` 源码树 `/root/sdk-src/binutils-2.47`。在源码树外建构建目录。明确指定三种 machine triplet，避免目标机上 `config.guess` 把 osx64 误认作别的系统。

```sh
export CC=/root/sdk-stage1/bin/gcc CXX=/root/sdk-stage1/bin/g++
export AR=/opt/osx64-sdk/v2/bin/ar RANLIB=/opt/osx64-sdk/v2/bin/ranlib
mkdir -p /root/sdk-build/selfhost/binutils-build
cd /root/sdk-build/selfhost/binutils-build
/bin/sh /root/sdk-src/binutils-2.47/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/binutils-out \
  --with-sysroot=/opt/osx64-sdk/v2/sysroot \
  --disable-nls --disable-gprofng --enable-gold=no \
  --disable-werror --disable-shared --enable-static --without-zstd \
  > /root/sdk-build/selfhost/binutils-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-gas all-ld all-binutils \
  > /root/sdk-build/selfhost/binutils-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install-gas install-ld install-binutils \
  > /root/sdk-build/selfhost/binutils-install.log 2>&1
```

这些 `all-*`/`install-*` 目标在 binutils 2.47 顶层 Makefile 中存在。它们也会构建所需的 BFD、opcodes、libiberty 等依赖；不要求先重编整个 GDB。配置或构建失败时，先看日志中的**第一条**错误，不要把旧 `as/ld` 移走。

最小验收应同时覆盖汇编、可重定位链接，以及 GCC 是否真的选用了新工具：

```sh
cat > /root/sdk-build/selfhost/probe.s <<'EOF'
.globl probe
probe:
    mov $7, %eax
    ret
EOF
/root/sdk-build/selfhost/binutils-out/bin/as -o /root/sdk-build/selfhost/probe.o /root/sdk-build/selfhost/probe.s
/root/sdk-build/selfhost/binutils-out/bin/ld -m elf_x86_64 -r \
  -o /root/sdk-build/selfhost/probe-reloc.o /root/sdk-build/selfhost/probe.o
/root/sdk-build/selfhost/binutils-out/bin/readelf -h /root/sdk-build/selfhost/probe-reloc.o
/root/sdk-stage1/bin/gcc -v -B/root/sdk-build/selfhost/binutils-out/bin/ \
  -c /root/sdk-build/selfhost/probe.s -o /root/sdk-build/selfhost/probe-gcc.o \
  > /root/sdk-build/selfhost/probe-gcc.log 2>&1
cat > /root/sdk-build/selfhost/probe.c <<'EOF'
#include <stdio.h>
int main(void) { puts("BINUTILS_OK"); return 0; }
EOF
/opt/osx64-sdk/v2/bin/gcc -v -B/root/sdk-build/selfhost/binutils-out/bin/ \
  -mstackrealign -fno-stack-protector \
  /root/sdk-build/selfhost/probe.c -o /root/sdk-build/selfhost/probe \
  > /root/sdk-build/selfhost/probe-link.log 2>&1
/root/sdk-build/selfhost/probe
```

在两个日志中确认 `as`/`ld` 来自新目录，程序应打印 `BINUTILS_OK`。链接测试先用带齐现有运行库的旧 SDK GCC，以单独定位新 binutils 的问题；随后再用第 1 步的新 GCC 重复一次。上面的 `probe.s` 没有 osx64 启动代码，**不能直接作为用户程序运行**。

## 3. 可选：从源码重编 GMP/MPFR/MPC

它们是运行 GCC 编译器所需的数学库，但不是当前 SDK 对用户程序公开的运行库。第 1 步先使用现成的目标机静态库，以便把 GCC 本体跑通。如果希望 v3 的这些依赖也在 osx64 上由源码编出，使用 `/root/sdk-src/{gmp-6.3.0,mpfr-4.2.1,mpc-1.3.1}`，依 GMP → MPFR → MPC 顺序试编；以下均**未在目标机执行**。

```sh
export CC='/root/sdk-stage1/bin/gcc -B/root/sdk-build/selfhost/binutils-out/bin/'
export CXX='/root/sdk-stage1/bin/g++ -B/root/sdk-build/selfhost/binutils-out/bin/'
mkdir -p /root/sdk-build/selfhost/gmp-build /root/sdk-build/selfhost/mpfr-build /root/sdk-build/selfhost/mpc-build
cd /root/sdk-build/selfhost/gmp-build
/bin/sh /root/sdk-src/gmp-6.3.0/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/deps/gmp --disable-shared --enable-static \
  > /root/sdk-build/selfhost/gmp-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/gmp-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/gmp-install.log 2>&1
cd /root/sdk-build/selfhost/mpfr-build
/bin/sh /root/sdk-src/mpfr-4.2.1/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/deps/mpfr --with-gmp=/root/sdk-build/selfhost/deps/gmp \
  --disable-shared --enable-static > /root/sdk-build/selfhost/mpfr-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/mpfr-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/mpfr-install.log 2>&1
cd /root/sdk-build/selfhost/mpc-build
/bin/sh /root/sdk-src/mpc-1.3.1/configure --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/deps/mpc --with-gmp=/root/sdk-build/selfhost/deps/gmp \
  --with-mpfr=/root/sdk-build/selfhost/deps/mpfr --disable-shared --enable-static \
  > /root/sdk-build/selfhost/mpc-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/mpc-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/mpc-install.log 2>&1
```

检查三个前缀中的 `include/` 和 `lib/*.a`。第 1 步的 GCC 已经链接了旧依赖；要让最终 GCC 使用这些新库，必须在**新的构建目录**重新 configure 并改 `--with-gmp/--with-mpfr/--with-mpc`。如果本节失败，可以继续使用原先 `/root/sdk-deps`，并在产物清单中注明。

## 4. 重编 newlib：先得到 `libc.a`、`libm.a`

使用已经应用 osx64 补丁的 `/root/sdk-src/newlib-4.6.0.20260123`。它保留上游其他架构目录，与仓库日常构建用的裁剪树不同；下面只复用 [`toolchain/newlib/build.sh`](../newlib/build.sh) 的核心配置，用目标机 GCC、as、ar 试编到独立前缀：

```sh
export CC_FOR_TARGET=/root/sdk-stage1/bin/gcc
export AR_FOR_TARGET=/root/sdk-build/selfhost/binutils-out/bin/ar
export AS_FOR_TARGET=/root/sdk-build/selfhost/binutils-out/bin/as
export LD_FOR_TARGET=/root/sdk-build/selfhost/binutils-out/bin/ld
export RANLIB_FOR_TARGET=/root/sdk-build/selfhost/binutils-out/bin/ranlib
export CFLAGS_FOR_TARGET='-O1 -g0 -fno-stack-protector -mstackrealign'
mkdir -p /root/sdk-build/selfhost/newlib-build
cd /root/sdk-build/selfhost/newlib-build
/bin/sh /root/sdk-src/newlib-4.6.0.20260123/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/newlib-out \
  --disable-newlib-supplied-syscalls --disable-multilib \
  --disable-newlib-multithread --disable-libgloss \
  --enable-newlib-io-float --enable-newlib-io-c99-formats \
  --enable-newlib-io-long-long \
  > /root/sdk-build/selfhost/newlib-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-target-newlib \
  > /root/sdk-build/selfhost/newlib-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install-target-newlib \
  > /root/sdk-build/selfhost/newlib-install.log 2>&1
```

这一阶段的产物**还不是可直接替换的完整 osx64 libc**。当前主线构建还会单独编译并链接 `crt0.o`、`crti.o`、`crtn.o`、`syscalls.o` 和 `sysapi.o`；它还将选定的 `fnmatch/glob/regex` 对象并入 `libc.a`，并安装 osx64 的补充头文件。若要发布新运行库，需将这些步骤从 [`toolchain/newlib/build.sh`](../newlib/build.sh) 和 [`makefile`](../../makefile) 一并移植到目标机，再对照旧 SDK 的文件清单测试新包。不要仅复制上面的 `libc.a` 覆盖现用版本。

## 5. 重编 C++ 静态运行库

`libstdc++.a`/`libsupc++.a` 与 C++ 头文件来自 GCC 源树的 `libstdc++-v3`，并非 newlib。首轮可在同一个 GCC 构建树试：

```sh
/opt/osx64-sdk/v2/bin/make -C /root/sdk-build/gcc-stage1 -j2 all-target-libstdc++-v3 \
  > /root/sdk-build/selfhost/libstdcxx-build.log 2>&1
/opt/osx64-sdk/v2/bin/make -C /root/sdk-build/gcc-stage1 install-target-libstdc++-v3 \
  > /root/sdk-build/selfhost/libstdcxx-install.log 2>&1
```

这仍会按**原 GCC configure 时的 sysroot**寻找头文件和库，不会自动使用第 4 步刚编出的 newlib。若目标是完全重建且互相匹配的运行库栈，应先在独立 sysroot 中安装、验证新 newlib，再用该 sysroot **新建 GCC 构建目录**，依次构建 `all-gcc`、`all-target-libgcc`、`all-target-libstdc++-v3`。当前 SDK 的选项见 [`build-sdk.sh`](build-sdk.sh)：单线程、静态链接、禁用 TLS、预编译头及若干尚不支持的库。不要直接打开这些选项来“补齐”运行库。

## 6. 构建 GNU Make、NASM 与构建用 shell

SDK 还包含 `make` 和 `nasm`；构建脚本依赖系统已有的 dash `/bin/sh`。使用 `/root/sdk-src/{make-4.4.1,nasm-3.02}` 试编，完成后运行 `make --version`、`nasm -v`。**这两种工具尚未用本轮新 GCC 在 osx64 上重编。**

```sh
export CC=/root/sdk-stage1/bin/gcc CXX=/root/sdk-stage1/bin/g++
mkdir -p /root/sdk-build/selfhost/make-build /root/sdk-build/selfhost/nasm-build
cd /root/sdk-build/selfhost/make-build
/bin/sh /root/sdk-src/make-4.4.1/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/tools-out --disable-nls \
  > /root/sdk-build/selfhost/make-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/make-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/make-install.log 2>&1
cd /root/sdk-build/selfhost/nasm-build
/bin/sh /root/sdk-src/nasm-3.02/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/tools-out \
  > /root/sdk-build/selfhost/nasm-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/nasm-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/nasm-install.log 2>&1
```

若要把 dash 本身也作为 SDK 工具重编，另行提供 `/root/sdk-src/dash-0.5.12`，在**独立构建目录**运行：

```sh
mkdir -p /root/sdk-build/selfhost/dash-build
cd /root/sdk-build/selfhost/dash-build
/bin/sh /root/sdk-src/dash-0.5.12/configure \
  --build=x86_64-elf --host=x86_64-elf \
  --prefix=/root/sdk-build/selfhost/tools-out \
  > /root/sdk-build/selfhost/dash-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 > /root/sdk-build/selfhost/dash-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install > /root/sdk-build/selfhost/dash-install.log 2>&1
```

这里使用旧 `make` 驱动构建是正常的：新 `make` 成功后再用它重新执行一次小型 Makefile。系统脚本使用的 `/bin/sh` 来自 OS 用户包，不能仅靠切换 SDK 版本来更新它。

## 7. 组装并按最终前缀重建 v3

第 1–6 步的安装前缀分散在 `/root/sdk-stage1` 和 `/root/sdk-build/selfhost/*-out`，适合验证，**不能直接把 GCC 目录改名当作 v3**。现有 SDK 的稳定布局在 [`README.md`](README.md)：编译器、binutils 和工具在 `bin/`，GCC 内建头及 `libgcc.a` 在 `lib/gcc/`，newlib 头、静态库、启动对象和 syscall 适配在 `sysroot/usr/`，C++ 头与静态库也须包含。

在真机持久分区建立真正的 v3 目录。先确认该路径尚不存在，不要让它指向构建目录：

```sh
test ! -e /opt/osx64-sdk/v3
mkdir -p /opt/osx64-sdk/v3/sysroot/usr/include /opt/osx64-sdk/v3/sysroot/usr/lib
```

先用**新的构建目录**把 binutils 重配为最终前缀；试验前缀中的 `ld` 可能含有旧路径，不能直接改名搬过来：

```sh
export CC=/root/sdk-stage1/bin/gcc CXX=/root/sdk-stage1/bin/g++
mkdir -p /root/sdk-build/selfhost/binutils-v3-build
cd /root/sdk-build/selfhost/binutils-v3-build
/bin/sh /root/sdk-src/binutils-2.47/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/opt/osx64-sdk/v3 \
  --with-sysroot=/opt/osx64-sdk/v3/sysroot \
  --disable-nls --disable-gprofng --enable-gold=no \
  --disable-werror --disable-shared --enable-static --without-zstd \
  > /root/sdk-build/selfhost/binutils-v3-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-gas all-ld all-binutils \
  > /root/sdk-build/selfhost/binutils-v3-build.log 2>&1
/opt/osx64-sdk/v2/bin/make install-gas install-ld install-binutils \
  > /root/sdk-build/selfhost/binutils-v3-install.log 2>&1
```

Make、NASM、dash 也在新的构建目录重复第 6 步，把 `--prefix` 改成 `/opt/osx64-sdk/v3`，以免复制带旧前缀的文件。接着将第 4 步 newlib 的头、`libc.a`、`libm.a` 与 osx64 专用头/对象安装进 `/opt/osx64-sdk/v3/sysroot/usr/`。这里**不能只复制 newlib 的两个 archive**：

- 按 [`toolchain/newlib/build.sh`](../newlib/build.sh) 的选定 POSIX 对象循环补齐 `libc.a`，并安装 `usr/newlib/include/` 的兼容头。
- 用目标机 GCC/NASM 重编 `usr/newlib/crt0.S`、`crti.S`、`crtn.S`、`syscalls.c` 和 `usr/pub/sysapi.asm`。后者依赖由 `host/gen_abi_asm.c` 生成的 `abi.inc`；相应编译选项和链接顺序以仓库 [`makefile`](../../makefile) 的 `NEWLIB_*`/ `newlib_program` 规则为准。
- 保留 `sysroot/lib -> usr/lib` 和其他 SDK 内部必要链接；先用 `gcc -v`、`gcc -print-search-dirs` 确认旧 v2 没有替新 v3 提供头或库。

适配对象可以先依照当前 Makefile 的编译选项在目标机单独生成；下面要求完整的 `/root/osx64-src` 与已经安装到 v3 的 newlib 头文件：

```sh
cd /root/osx64-src
mkdir -p /root/sdk-build/selfhost/abi
libdir=/opt/osx64-sdk/v3/sysroot/usr/lib
incdir=/opt/osx64-sdk/v3/sysroot/usr/include
gccinc=$(/root/sdk-stage1/bin/gcc -print-file-name=include)
/root/sdk-stage1/bin/gcc -O2 -std=c11 -o /root/sdk-build/selfhost/abi/gen_abi_asm \
  host/gen_abi_asm.c
/root/sdk-build/selfhost/abi/gen_abi_asm /root/osx64-src /root/sdk-build/selfhost/abi/abi.inc
for name in crt0 crti crtn; do
  /root/sdk-build/selfhost/tools-out/bin/nasm -f elf64 -g \
    -o "$libdir/$name.o" "usr/newlib/$name.S"
done
/root/sdk-build/selfhost/tools-out/bin/nasm -f elf64 -g -I/root/sdk-build/selfhost/abi/ \
  -o "$libdir/sysapi.o" usr/pub/sysapi.asm
/root/sdk-stage1/bin/gcc -O2 -o "$libdir/syscalls.o" \
  -nostdinc -isystem "$incdir" -isystem "$gccinc" \
  -Iusr/newlib/include -Iusr/include -D__osx64__ \
  -m64 -ffreestanding -nostdlib -fno-builtin -fno-stack-protector \
  -mcmodel=large -mno-avx -mmmx -msse -mstackrealign \
  -c usr/newlib/syscalls.c
```

这段命令**尚未在目标机验证**，须再按 [`toolchain/newlib/build.sh`](../newlib/build.sh) 将选定的 POSIX 对象并入 `libc.a`，并核对完整的补充头文件清单。不能因为这五个对象编译成功就认为 sysroot 已完整；在进入下方最终 GCC 构建前，先用 v3 的库和启动对象链接、运行一个 newlib C 程序。

完成 sysroot 后，在**又一个空的 GCC 构建目录**重配最终 GCC。这里的固定前缀是将来目标机上的真实路径，不再是 `/root/sdk-stage1`：

```sh
export CC=/root/sdk-stage1/bin/gcc CXX=/root/sdk-stage1/bin/g++
mkdir -p /root/sdk-build/selfhost/gcc-v3-build
cd /root/sdk-build/selfhost/gcc-v3-build
/bin/sh /root/sdk-src/gcc-16.2.0/configure \
  --build=x86_64-elf --host=x86_64-elf --target=x86_64-elf \
  --prefix=/opt/osx64-sdk/v3 \
  --with-sysroot=/opt/osx64-sdk/v3/sysroot \
  --with-native-system-header-dir=/usr/include \
  --with-as=/opt/osx64-sdk/v3/bin/as \
  --with-ld=/opt/osx64-sdk/v3/bin/ld \
  --with-gmp=/root/sdk-build/selfhost/deps/gmp \
  --with-mpfr=/root/sdk-build/selfhost/deps/mpfr \
  --with-mpc=/root/sdk-build/selfhost/deps/mpc \
  --with-newlib --enable-languages=c,c++ --enable-threads=single \
  --disable-bootstrap --disable-gcov --disable-shared --enable-static \
  --disable-nls --disable-libssp --disable-libquadmath --disable-libgomp \
  --disable-libatomic --disable-libstdcxx-threads --disable-libstdcxx-time \
  --disable-libstdcxx-pch --disable-libstdcxx-debug \
  --disable-libstdcxx-parallel --disable-tls --disable-lto \
  --disable-plugin --disable-multilib --disable-libgloss \
  --without-isl --without-zstd \
  > /root/sdk-build/selfhost/gcc-v3-configure.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-gcc > /root/sdk-build/selfhost/gcc-v3-build.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-target-libgcc \
  > /root/sdk-build/selfhost/gcc-v3-libgcc.log 2>&1
/opt/osx64-sdk/v2/bin/make -j2 all-target-libstdc++-v3 \
  > /root/sdk-build/selfhost/gcc-v3-libstdcxx.log 2>&1
/opt/osx64-sdk/v2/bin/make install-gcc install-target-libgcc \
  install-target-libstdc++-v3 > /root/sdk-build/selfhost/gcc-v3-install.log 2>&1
```

如果第 3 步未重编 GMP/MPFR/MPC，把 `--with-*` 改成原 `/root/sdk-deps/*`。安装命令尚未在 osx64 验证；先核对它写入的是真机持久目录 `/opt/osx64-sdk/v3`，而非旧 v2。GCC 对 `--prefix`、sysroot、as 和 ld 的路径有内建记录，切换 `/opt/osx64-sdk/current` 不会自动改写这些路径。v3 自始至终使用最终绝对路径，避免 GCC 内建路径与移动后的目录不一致。

## 8. 验收与发布门槛

1. 新 SDK 中应有 `gcc`、`g++`、`cc1`、`cc1plus`、`as`、`ld`、`ar`、`ranlib`、`nm`、`objcopy`、`readelf`、`make`、`nasm`，以及 `libgcc.a`、`libc.a`、`libm.a`、`libstdc++.a`、`libsupc++.a`、启动对象和 osx64 syscall 适配；dash 由系统 `/bin/sh` 提供。逐项检查版本与 ELF 架构。
2. 检查编译器实际搜索路径：`gcc -v`、`gcc -print-search-dirs`、`gcc -print-file-name=libgcc.a`；C++ 再查 `libstdc++.a`。确认没有悄悄拾取旧 SDK 的对应文件，也确认 `as/ld` 来自 v3。
3. 用新工具编译、汇编、链接并**运行** C/C++ 小程序；再用含 `printf`、`malloc`、文件 I/O 和 C++ `std::vector` 的程序验证运行库。运行前检查 `readelf -h` 为 x86-64 ELF。进一步用 v3 编译本项目的用户态程序，尤其是 newlib 程序和 NASM 对象。
4. 对每一层保留 configure/build/install 日志和产物清单。只有真机上 v3 的编译、链接及运行检查完成，才考虑切换 `/opt/osx64-sdk/current`。旧 v2 保留为种子和回退。

本轮 GCC 的有效编译时间约 90 分钟（KVM、4 vCPU、`make -j2`，多次续编累计）；其它组件和最终重编尚无 osx64 实测耗时。严格的 GCC 三阶段产物比较也未执行；本指南完成的是目标机自编 SDK 的路线，不把单次 `all-gcc` 等同于三阶段自举。
