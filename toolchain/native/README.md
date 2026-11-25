# 原生 SDK：仓库内构建约定

本目录维护 SDK 源码清单、补丁和构建方案。源码由
[get-srcs.sh](get-srcs.sh) 准备到 `target/sdk-sources/src/`；
对象文件、临时 sysroot 和宿主构建工具放在 `target/build/`；
可安装的目标机目录放在 Git 忽略的 `sdk/root/opt/osx64-sdk/<版本>/`。
这些路径都以 osx64 仓库为根。完整来源、哈希和补丁见
[SOURCES.md](SOURCES.md)。

## 构建入口

在仓库根目录准备固定源码后运行 `make sdk`；它会构建项目 newlib、
启动对象，以及从固定源码生成宿主交叉工具、目标机依赖库、
binutils、Make、NASM 和 GCC C/C++。安装树位于
`sdk/root/opt/osx64-sdk/v2/`。`make installer-image` 依赖这个入口，
生成带 SDK 的安装镜像。完整命令见
[安装文档](../../docs/install/01-installer-image.md)，阶段、配置缓存和
目标机自编边界见 [FULL-SDK-BUILD.md](FULL-SDK-BUILD.md)。

在开发机执行 `make target-source-bundle` 可准备并打包源码；将包
解到目标机仓库目录后，运行 `make target-sdk` 重编 v3 SDK，运行
`make target-stage` 构建内核和用户程序暂存树。这两个入口不调用
Linux 制盘脚本；命令顺序见[目标机编译](../../docs/install/03-build-on-target.md)。

## 安装后的路径

| 目标机路径 | 用途 |
| --- | --- |
| `/opt/osx64-sdk/<版本>/` | 编译器、binutils、静态库和 sysroot |
| `/opt/osx64-sdk/current` | 当前版本链接 |
| `/usr/local/bin/` | 指向 `current/bin/` 的公开命令链接 |
| `/usr/include` | 指向 SDK sysroot 头文件的运行时链接 |

GCC 在配置时写入最终前缀和 sysroot；移动目录或只改 `current`
不会修改这些内建路径。SDK 属于 SYSTEM 分区，不属于 `/run/os`
所选的用户程序版本。磁盘位置见
[安装布局](../../docs/install/disk-layout.md)。
