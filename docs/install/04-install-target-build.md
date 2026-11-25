# 4. 用 8570p 自编产物安装第二只 U 盘

本阶段只读取[第三阶段](03-build-on-target.md)中
`/root/osx64-src/` 仓库内的构建产物。目标是另一只可清空的
512 字节逻辑扇区 U 盘；源码 U 盘、系统内置盘和目标 U 盘
必须按型号、序列号、容量分别识别，不能按 `/dev/sdX` 猜测。
目标盘的全部原有数据将被覆盖。

## 输入与落点

| 目标仓库中的输入 | 第二只 U 盘上的位置 |
| --- | --- |
| `target/stage/<配置>/default/boot/` | BOOT 分区根目录；菜单使用目标 SYSTEM UUID |
| `target/stage/<配置>/default/system/os/` | SYSTEM `/os/fallback/` |
| 同次构建的 `kernel.elf` | BOOT `/kernels/fallback/kernel.elf`，SYSTEM `/os/fallback/kernel.elf` |
| `target/toolchain/grub/2.16/boot.img` | 整盘 MBR 前 440 字节 |
| 按目标 BOOT UUID 生成的 `core.img` | 整盘 LBA 1 起的嵌入区 |
| `sdk/root/opt/osx64-sdk/<版本>/` | SYSTEM `/opt/osx64-sdk/<版本>/` |
| `target/toolchain/grub/2.16/` | SYSTEM `/opt/osx64-grub/2.16/` |

分区与运行时目录的完整协议见[磁盘布局](disk-layout.md)。
先确认目标盘未挂载且没有打开的分区文件，建立新的 MBR、活动
BOOT ext2、SYSTEM ext2 和不与其他盘重复的 UUID。复制时
保留权限及符号链接；依据新 UUID 重写目标 GRUB 菜单，生成
同源 core，并检查引导代码、嵌入区长度和分区表边界。
同步后检查错误、卸载、确认设备安全离线。

用户自建服务不在版本目录中。若第二只 U 盘启动后也要运行它们，
另行复制 `/etc/services/user/` 下的服务定义及 `.enabled` 标记，
并复制它们引用的程序和数据；系统自带服务随版本目录进入目标盘。

## 独立启动验收

拔掉源码 U 盘，关闭或跳过 PXE，从第二只 U 盘的 Legacy BIOS
项启动。核对 GRUB 选中的 BOOT UUID、内核挂载的 SYSTEM UUID、
`/boot`、`/persist`、`/run/os` 和 `/opt/osx64-sdk/current`
均属于目标盘。编译并运行一个小型用户程序，再关机重启一次。

## 仍需实现的安装入口

目前尚无目标机命令把分区创建、ext2 格式化、UUID、文件复制、
GRUB 写入和错误处理串成可靠的整盘安装流程。现有
`makeiso.sh` 是 Linux 宿主脚本，不能在 8570p 上执行；
把宿主预制镜像直接 `dd` 到 U 盘也不能验收“目标机自编并安装”。
目标机安装器完成后，本页才能补上逐条可执行命令。
