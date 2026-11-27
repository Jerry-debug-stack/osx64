# 安装与仓库内构建路线

以下四篇按期望的操作顺序组织。源码、补丁、构建对象和可安装
SDK 都位于 osx64 仓库内；目标机也复制同一棵仓库后在其中构建。
[磁盘布局](disk-layout.md)是 BOOT、SYSTEM、UUID 和运行时路径
的共同约定。

| 阶段 | 文档 | 当前边界 |
| --- | --- | --- |
| 1 | [构建安装镜像](01-installer-image.md) | 开发机从仓库源码构建系统、GRUB 和原生 SDK，生成安装镜像 |
| 2 | [安装内置盘](02-install-from-installer.md) | 从安装 U 盘手工分区、复制系统、生成 GRUB core 并启动；尚无一键安装器 |
| 3 | [8570p 仓库内编译](03-build-on-target.md) | `target-sdk` 编 SDK 与 GRUB，`target-stage` 编系统；真机完整运行仍待验证 |
| 4 | [安装自编 U 盘](04-install-target-build.md) | 需要第 3 阶段产物和目标机安装命令 |

第 1 阶段的源码构建入口已经接通；第 3 阶段的目标机入口仍须
在 8570p 运行验收。第 2 阶段已有手工操作命令，尚未经过完整真机
安装验收；第 4 阶段的目标机一键安装命令尚未实现。
源码版本与补丁见 [SDK 源码清单](../../toolchain/native/SOURCES.md)，
SDK 构建依赖见[完整构建协议](../../toolchain/native/FULL-SDK-BUILD.md)，
GRUB 工具包见[GRUB 文档](../../toolchain/grub/README.md)。
