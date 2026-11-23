# 用户程序版本

普通启动从 `/root/os` 开始，可执行文件放在其 `bin/` 下。版本文件集中在 `/root/.os/`：`releases/<ID>/` 存用户包，`select-0` 和 `select-1` 存双份选择记录。若有有效选择记录，内核改用 `/root/.os/releases/<ID>`；`user=module` 则从 `/run/os` 运行网络提供的用户包，不改变磁盘选择。`/root/etc` 和 `/root/var` 是本机配置与日志，不随用户包版本切换。`legacy` 是版本工具对 `/root/os` 的内部名称。

保持单一磁盘用户程序目录时，从 `user=module` 启动后运行 `osctl install-root`。它把 `/run/os` 复制并逐文件读回到 `/root/.os/install-next`，同步后将旧 `/root/os` 暂时移到 `/root/.os/install-previous`，再次同步，激活新目录并删除旧目录。若在两次改名之间断电，启动内核会尝试把 `install-previous` 移回 `/root/os`；无法改名时会直接从旧目录启动，供人工修复。正常完成后没有旧用户包副本。它不改 `/root/etc`、`/root/var`、GRUB 或内核。ext2 没有事务，磁盘元数据损坏仍需 fsck。

在内存用户包启动后运行 `osctl install`，会把 `/run/os` 复制到新的版本目录，并打印 ID。它只安装，不激活。`osctl use ID` 选择下次**磁盘用户态启动**使用的版本；`osctl use legacy` 选择原来的 `/root/os`。`osctl rollback` 选择上一条有效记录。`osctl list` 只列出完整、可启动的磁盘用户程序版本，`*` 标出下次磁盘启动会选用的版本，`(running)` 标出当前正在运行的磁盘版本；从内存用户包启动时不会有 `(running)`。`osctl status` 列出原始选择记录和所有版本目录，供排查未完成的安装。`osctl remove ID` 删除未运行且不被任一有效选择记录引用的版本。

也可以在已经运行的系统中下载当前构建生成的 `boot-bundle-default.tar` 或其 gzip 文件，再执行 `osctl install-archive /run/user-update.tar.gz`，无需先以 `user=module` 重启。安装后仍须单独执行 `osctl use ID`；当前进程不会被替换，下一次磁盘用户态启动才切换。归档必须是以 `os/` 开头的 ustar，只支持普通文件和目录；压缩时使用标准 gzip/DEFLATE。解包上限为 64 MiB、单文件 16 MiB、1024 项。路径穿越、截断、损坏的 gzip 校验、缺少 ELF `os/bin/bash` 都会拒绝，且不会改变选择记录。失败的版本目录会尽量清理；若清理失败，可通过 `osctl status` 找到未完成目录，再由 `osctl remove ID` 删除。

gzip 解码使用移植的 miniz inflate 核心，版本和许可证见 `vendor/miniz/README.osx64`。用户也可直接使用 [`gzip`](../gzip/README.md) 压缩、解压或校验普通文件。gzip 的 CRC32 用于发现传输损坏，不证明发布者身份；从不可信更新源安装时还需要签名验证。

安装顺序是复制并读回文件、`sync`、写完成标记、再次 `sync`。只有带完成标记和 `bin/bash` 的目录可以被选择。选择记录交替写入两个文件，含代数和校验值；内核优先使用代数较大的有效记录，如果对应版本不完整，则尝试另一条记录，最后回到 `/root/os`。切换本身只改选择记录，不移动正在运行的目录。

这里的版本只包含用户程序。内核与 GRUB 仍由各自的启动路径管理。选择 `legacy` 时，管理工具位于 `/root/os/bin/osctl`；从内存用户包启动时则位于 `/run/os/bin/osctl`。ext2 尚无事务，因此掉电后的文件系统损坏仍可能需要 fsck；双记录用于恢复选择文件的部分写入，不能替代文件系统事务。
