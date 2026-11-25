# osctl 与磁盘版本

BOOT、SYSTEM 和运行时路径的完整对应关系见 [磁盘布局](../../docs/install/disk-layout.md)。

`osctl` 使用 newlib 构建。SYSTEM 挂载在 `/persist`，磁盘用户程序位于
`/persist/os/fallback` 或 `/persist/os/vXXXXXXXX`，当前运行版本由 `/run/os` 链接指向。BOOT 挂载在
`/boot`，匹配的内核位于 `/boot/kernels/<ID>/kernel.elf`；
`/boot/boot.cfg` 的 `set os_release=<ID>` 决定下次磁盘启动选择。
GRUB 菜单另有独立的 fallback 项。`user=module` 时 `/run/os` 是内存用户包。

`osctl install` 把 `/run/os` 复制到新版本目录，将其中的 `kernel.elf`
复制到 BOOT，确认落盘后写 `.release-ready` 标记。它不会改变启动选择。
`osctl install-root` 等价于安装后选择新版本。`osctl use ID` 检查用户包、
内核和 GRUB 菜单，更新 `/boot/boot.cfg`；`osctl rollback` 选择 fallback。
`osctl list` 列出完整版本，`osctl status` 还显示未完成的版本；
`osctl remove ID` 拒绝删除当前运行或下次启动选中的版本，同时删除其
用户目录和 BOOT 内核。版本切换在重启后生效，不替换当前进程。

`osctl install-archive FILE` 从 `os/` 开头的 ustar 或 gzip 压缩的 ustar
安装新版本。归档只支持普通文件和目录，上限为总解包 96 MiB、单文件
16 MiB、1024 项；路径穿越、截断、gzip 校验错误以及缺少 ELF
`os/bin/osh`、`os/bin/sh` 或 `os/kernel.elf`
均会拒绝。失败不会更改启动选择，未完成目录会尽量清理。gzip 解码使用
移植的 miniz，许可证见 `vendor/miniz/README.osx64`。

旧版 `osctl` 仍检查 `bin/bash`，不能直接安装这次改名后的归档。升级旧版
系统时先从新版 PXE 用户包启动，再用新版 `osctl` 安装；新版不提供
`/bin/bash` 的永久别名，以免将 dash 或自写 shell 误称为 GNU Bash。

安装和选择需要检查同步错误，因此 `osctl` 使用 `<osx64.h>` 的
`os_sync()` 扩展；标准 POSIX `sync()` 没有返回值。ext2 无事务，掉电后
文件系统损坏仍可能需要 fsck。安装只校验文件内容和版本就绪条件，
不验证更新发布者身份。
