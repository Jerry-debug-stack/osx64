# osx64 安装布局

这是项目内的磁盘安装约定。完整路线与当前可执行程度见
[安装文档索引](README.md)。
下面的路径分清三种视角：**整盘扇区**、**分区文件系统根目录**、
**系统启动后的挂载路径**。安装器不能把它们混为一谈。

## BIOS/MBR 磁盘

首轮目标是 512 字节逻辑扇区、Legacy BIOS/MBR。分区表和文件系统
位置由目标盘容量决定；唯一固定的引导约束是第一分区之前留出足够
容纳 `core.img` 的嵌入区。目前宿主 [`makeiso.sh`](../../makeiso.sh)
生成的 **512 MiB 验证镜像**采用下表的具体几何，不代表今后所有
实盘必须只有 512 MiB：

`make installer-image` 在仓库内的完整 SDK 安装树已备好时使用同一
1 MiB 嵌入间隙与 32 MiB BOOT，整盘扩到 2 GiB；SYSTEM 从
33 MiB 延伸到倒数 1 MiB，容纳 SDK 及 GRUB 制盘工具。下表的
最后两个 LBA 范围只适用于 512 MiB 镜像。

| 位置 | 当前镜像内容 | 安装约束 |
| --- | --- | --- |
| LBA 0，字节 0–439 | GRUB `boot.img` 引导代码 | 只写代码部分，保留 MBR 其他字段 |
| LBA 0，字节 440–511 | 磁盘标识、四项分区表、`55 aa` 签名 | 分区工具创建，不被 `boot.img` 覆盖 |
| LBA 1–2047 | `core.img`，其余为空 | `core.img` 从 LBA 1 开始且不能覆盖 BOOT |
| LBA 2048–67583 | 分区 1：32 MiB BOOT，ext2，活动分区 | 独立随机 BOOT UUID |
| LBA 67584–1046527 | 分区 2：478 MiB SYSTEM，256 字节 inode 的 ext 扩展时间子集 | 独立随机 SYSTEM UUID |
| LBA 1046528–1048575 | 未分配尾部 1 MiB | 仅当前验证镜像如此 |

`boot.img` 的扇区指针必须指向 LBA 1；当前生成的 `core.img` 首扇区
在 LBA 1，后续扇区从 LBA 2 开始。安装前应验证指针、blocklist 和
`core.img` 实际长度，不能只因它叫 `core.img` 就写入。

## 分区根目录中的文件

以下路径相对于各自的**分区根目录**，不是相对于运行时 `/`：

```text
BOOT (分区 1)
├── osx64-boot.marker
├── boot.cfg                     # 可选：set os_release=<版本>
├── grub/
│   └── grub.cfg
└── kernels/
    ├── fallback/kernel.elf
    └── <版本>/kernel.elf         # osctl 安装版本时增加

SYSTEM (分区 2)
├── os/
│   ├── fallback/
│   │   ├── bin/
│   │   ├── etc/
│   │   ├── licenses/
│   │   └── kernel.elf
│   └── <版本>/...                # osctl 安装版本时增加
├── etc/
├── var/
├── home/root/
├── opt/
└── local/{bin,lib}/
```

`core.img` 内嵌的配置按 **BOOT UUID** 找到分区 1，然后从它读取
`/grub/grub.cfg`。`grub.cfg` 的 `root=UUID=<SYSTEM_UUID>` 指向分区
2，决定内核挂载哪个根盘。两种 UUID 在目标 U 盘上各生成一次；
不得沿用内置 AHCI 盘或源码 U 盘的 UUID。`/boot/boot.cfg` 在运行时
可由 `osctl` 修改，GRUB 看到的是 BOOT 分区根目录的 `/boot.cfg`。

SYSTEM 上的 `/os/fallback` 是可启动用户版本，不是 SDK 安装前缀。
如果只验证这个 U 盘能启动，`/opt` 和 `/local` 可以是空目录；
要让该 U 盘启动后还能原生编译，才另行安装 SDK 到
`/opt/osx64-sdk/<版本>/`，并设置 `current` 链接。GRUB 构建工具
`/opt/osx64-grub/2.16/` 同理，不是启动时必需的 BOOT 内容。

## 启动后的路径

内核把 SYSTEM 切换为 `/`，随后在**同一块物理盘**上寻找唯一
标为活动且具有 `osx64-boot.marker` 的 BOOT 分区并挂到 `/boot`。
磁盘启动时 `/run/os` 指向 `/os/<所选版本>`；`/bin` 和
`/usr/bin` 通向 `/run/os/bin`。`/etc`、`/var`、`/opt` 和
`/home/root` 是 SYSTEM 上的持久目录；`/root` 指向 `/home/root`，
`/usr/local` 指向 `/local`。`/dev`、`/sys`、`/run`、`/tmp`
在切换根后挂接为虚拟或临时文件系统。

## 构建产物如何进入磁盘

| 构建位置 | 安装位置 |
| --- | --- |
| `target/build/<配置>/kernel/kernel.elf` | BOOT `/kernels/fallback/kernel.elf`，并随用户版本保留在 SYSTEM `/os/fallback/kernel.elf` |
| `target/stage/<配置>/<preset>/boot/` | 复制到 BOOT 分区根目录，安装时把菜单的 SYSTEM UUID 改为新盘 UUID |
| `target/stage/<配置>/<preset>/system/os/` | 复制到 SYSTEM `/os/fallback/` |
| `target/toolchain/grub/2.16/boot.img` | 只把前 440 字节写到整盘 MBR 代码区 |
| 针对新 BOOT UUID 生成的 `core.img` | 从整盘 LBA 1 写入嵌入区，不作为文件放进 BOOT |
| `target/toolchain/grub/2.16/{bin,i386-pc}` | 可选：SYSTEM `/opt/osx64-grub/2.16/`，供运行中的系统再次制作引导盘 |
| `sdk/root/opt/osx64-sdk/<版本>/` | 可选：SYSTEM `/opt/osx64-sdk/<版本>/`；源码和临时构建树不进入目标启动盘 |

宿主 `target/build/toolchain/grub/host-install/` 只用于 Linux 端制作
镜像，不复制进 BOOT。`makeiso.sh` 已实现上述验证镜像布局；在
8570p 上从安装盘安装内置盘的[手工步骤](02-install-from-installer.md)
已经列出；从单个产物自动安装到另一只 U 盘的工具仍待实现，不能把
`makeiso.sh` 当成目标机命令。

## 目标机磁盘工具

| 操作 | 已有工具 | 格式与边界 |
| --- | --- | --- |
| BIOS 安装盘 MBR 分区 | `mbedit` | 按字节访问整盘；保留 LBA 1 起的 GRUB core 嵌入区 |
| UEFI 盘 GPT 分区 | `gptedit` | 写主副 GPT；ESP、BOOT、SYSTEM 分别建分区 |
| BIOS BOOT 文件系统 | `mkfs.ext2` | 128 字节 inode，供当前 GRUB core 读取 |
| SYSTEM 文件系统 | `mkfs.ext2 --ext-time` | 256 字节 inode，扩展文件时间；旧内核不得写挂 |
| UEFI ESP 文件系统 | `mkfs.fat32` | 写双 FAT、FSInfo 与引导扇区；不负责 EFI 文件安装 |

上述工具已覆盖当前手工安装所需的分区和文件系统创建，因此本轮不引入
Parted 或其他磁盘编辑库。安装引导代码和 EFI 文件仍按各自的安装步骤
处理，不能把格式化等同于可启动。
