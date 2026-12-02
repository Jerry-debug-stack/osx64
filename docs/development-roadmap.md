# 后续开发 TODO

按下列顺序推进，每项独立提交，说明原理、行为变化和验证结果。功能先在 QEMU/KVM 的临时镜像中验收；真机部署及破坏性测试另行安排。完成一项后在此勾选，并写明尚存的已知边界，不以某一次启动成功代替验收。

已完成的基础：SSH 非交互命令、GPT 主副表识别与 `gptedit`、ext2 三级间接块正常路径。ext2 三级间接块的 I/O 故障回滚尚缺注入验证；不把它误记为已完成的故障路径。

## 1. 收尾文件映射

ext2 `MAP_SHARED` 已在 `3fa8d0f` 接通；当前不是从零开始实现。设计与现有回归见 [文件页映射](storage/file-page-mmap.md)。

进度：`37bc62b` 将共享映射的 EOF 检查与内核写凭证领取合并到同一锁区间，避免与截断交错；`21ae48e` 在预装页引用表前拒绝超预算及超出分配器计数范围的映射；`cda5e8c` 将写缺页的 EOF 检查和 PTE.W 授权也与截断串行化。`b5cbdb0` 的故障注入验证了两次设备 EIO 后首次 `fsync` 报错、再次同步成功、重启后数据持久。双 CPU KVM 共享映射回归通过。`fork/munmap/exit/exec` 的页表引用、缓存页 pin、inode 和挂载引用按入口及失败路径复核完成。

- [x] 复核写回失败与重试、截断和写缺页交错、`munmap/exit/exec` 的页与 inode 引用；把发现的问题分别修正。
- [x] 回归双进程共享、`fork`、普通 `read/write` 互见、`fsync`、重启后读取、EOF/SIGBUS、取消链接后关闭；必要时增加定点交错，不重复无目的跑完整镜像。
- [x] 核对同步接口和脏页记录的失败语义；记录仍未支持的映射类型及限制。

完成标准：已支持的映射路径没有已知的悬空引用或漏写；失败会明确返回或保留待写脏页。

已知边界：`MAP_SHARED` 仅支持 ext2 普通文件并预装固定页引用；`MAP_PRIVATE` 是映射时快照；尚无 `msync/mprotect`。映射与已挂载分区的原始块写入不保证一致。上述重启验证通过正常 `reboot -f`，不是突然断电恢复测试。

## 2. USB 意外拔出恢复

进度：已梳理 xHCI、EHCI、UHCI、Hub、BOT、块设备与 VFS 的离线引用。设备确认离线后，无法再重试的脏文件页会被丢弃，在线 I/O 错误仍保留重试机会。之前 EHCI 挂载读取偶发卡住、UHCI 重插扫描超时，定点诊断显示根因是本地 TSC 截止时间被反复重设并推迟：无 USB 的对照中 20 ms 睡眠也曾晚到 1–10 秒。现在重新设定时保留已经更早的硬件截止时间。双 CPU KVM 中，无 USB 的 15 秒对照未再出现长时短睡眠延迟；EHCI 两轮挂载读取通过（9/9），EHCI 与 UHCI 已挂载误拔、旧 fd 报错、卸载、重插扫描和重挂读取均通过（各 19/19）。此前的 xHCI 对照也通过。测试脚本在 `tests/ehci_mounted_read_qemu.sh` 与 `tests/usb_unplug_qemu.sh`；诊断日志仅保存在临时目录，未纳入内核。真机 USB 误拔仍未验收。

- [x] 盘点 xHCI/EHCI/UHCI、Hub、BOT、块设备到 VFS 的离线状态和引用关系；区分主动 `usb unplug` 与突然消失。见 [USB 离线与引用](architecture/usb-removal.md)。
- [x] 让在途及后续 I/O 有界失败；停止使用离线设备的 DMA，唤醒等待者，不让一个盘的错误阻塞其他盘的同步或 I/O。
- [x] 在 QEMU 中注入拔盘、传输失败及重复 `usb scan`；验证未挂载盘、已挂载盘、打开 fd、脏缓存和重新插入。真机仅在明确安全边界后验证。

完成标准：误拔不会卡住全系统或留下可访问的失效对象；重新插入仍由用户手动扫描。

## 3. SYSTEM 分区直接作为 `/`

启动早期仍以 RAMFS 承载 `/`；找到 SYSTEM 后，现将 SYSTEM 提升为真正的 `/`，迁移 devfs/sysfs，并分别挂载临时 `/run` 和 `/tmp`。启动时序、路径与引用见 [SYSTEM 根切换说明](storage/system-root-transition.md)。本项不依赖 ext3/ext4。

- [x] 先列出启动时序与绝对路径清单：`/run/os`、字体、服务配置和日志、SSH 密钥、网络配置、SDK、BOOT 挂载点，以及任务的 root/cwd 与现有 mount 引用。
- [x] 在扫描出 SYSTEM 后安全切换到磁盘根；将 `/run`、`/dev`、`/sys` 等易失或虚拟目录挂到新根，按依赖顺序建立版本选择与服务环境。
- [x] 更新镜像、安装文档和用户包路径；QEMU 验证磁盘用户程序及 GRUB 模块用户包、字体、`svc`/SSH、重启后持久链接和文件、UTF-8 路径回归。`umount /` 返回 busy。
- [x] 对根盘 I/O 失败做定点注入验证。`tests/system_root_fault_qemu.py` 从 ext2 元数据定位根 inode 与根目录数据块，再按块缓存的 4 KiB 读取起点设定 blkdebug 扇区。双 CPU KVM 中，根 inode 读取失败停在挂载错误，根目录读取失败停在目录准备错误；两者均未进入 Shell。此前按超级块所在扇区注入未命中，是因为实际缓存填充从对齐的 4 KiB 起点发出。

完成标准：运行时 `/` 确为 SYSTEM；版本选择和原有公共路径仍可用；早期对象与任务不指向已废弃的 RAMFS 根。

## 4. GRUB UEFI 启动实验

- [x] 建立独立的 GRUB `x86_64-efi` 构建与 OVMF 镜像，准备 EFI System Partition；不改变现有 Legacy BIOS 启动产物。
- [x] 验证当前 Multiboot 1 入口在 EFI GRUB 下的实际信息结构、内存图、帧缓冲与模块加载；EFI 下无法从 BIOS 低内存找到 RSDP，故增加 Multiboot2 入口及早期信息适配。已验证内存图、RGB 帧缓冲、ACPI 和用户包模块。
- [x] 用 EFI GRUB 加载现有 ext2 BOOT 上的内核、挂载 ext2 SYSTEM 并启动到 Shell；宿主工具与制盘步骤见 [UEFI/OVMF 启动实验](install/uefi-ovmf-experiment.md)。

完成标准：OVMF 下稳定启动；无需先实现内核 FAT32 驱动。真机 UEFI 测试单独排期。

验证：OVMF/Q35 双 CPU 常规用户包及 49 MiB GRUB 模块用户包均进入 Shell，SYSTEM 成为 `/`，BOOT 挂载 `/boot`，字体加载；Legacy BIOS 双 CPU 启动和 Shell 命令对照通过。原 AP INIT deassert ICR 值误选 NMI delivery mode，已按 INIT 触发/撤销编码修正。EFI 文件现可由开发机按 BOOT UUID 生成，目标机复制到 ESP 后在 OVMF 下加载共用 `grub.cfg` 和选中版本；真机 UEFI 启动仍待验证。

## 5. FAT32 与磁盘工具

进度：已完成 FAT32 的只读挂载、目录与文件读取；MBR FAT32 和 GPT EFI System 分区均可识别。VFAT 长目录项经序号与校验和验证后转换为 UTF-8，短名解释 Windows 小写标志位；循环簇链、越界簇、坏 BPB 会报错。目录 fd 保存迭代位置，避免每个目录项重新扫描。QEMU 临时镜像的 MBR/GPT、中文名称、多簇文件和三类损坏输入回归通过。具体边界见 [FAT32 读取与格式校验](storage/fat32-readonly.md)。`mkfs.fat32` 现可在目标机建立分区内的 FAT32 格式；由目标机生成的镜像通过宿主 `fsck.fat` 和 `mtools` 检查，使用方法见 [FAT32 分区格式化](storage/fat32-format.md)。内核现可新建、覆盖、追加、截短、扩长、删除及重命名普通文件，也可新建、删除空目录及跨目录移动目录；UTF-8 长名写入 VFAT 目录项并配唯一短名，跨簇分配和释放更新两份 FAT 与 FSInfo。名称冲突检查使用固定 Unicode 18 简单大写表，QEMU 的 BMP 与补充平面大小写对照通过。FAT 时间属性及 `stat/fstat` 已接通，QEMU 中设置 2040 年时间后从磁盘目录项读回通过。同步落盘和剩余限制见 [FAT32 写入进度](storage/fat32-write.md)。持续写回失败注入已验证 `fsync` 报 `EIO`、另一块盘可读且 FAT32 盘未出现虚假的成功写入；FAT 第二副本写失败已定点注入：写入报 `EIO`、本次挂载后续元数据写入被阻止、旧文件可读，宿主 `fsck.fat` 通过。多扇区长名写到短目录项失败及跨目录移动时更新 `..` 失败已定点注入；前者留下可由 `fsck.fat` 删除的孤立长目录项，后者回滚新名字且宿主检查通过。本轮以 Linux `mkfs.fat`/`mtools` 与 osx64 的双向互操作为验收条件；当前构建的读取、创建和大小写回归分别通过 28/28、15/15、9/9 步，写回镜像由 Linux `fsck.fat` 和 `mtools` 检查。Windows 创建的样本留作可选交叉验证。

- [x] FAT32 只读、目录遍历、损坏链及边界校验，及创建、覆盖、扩展、截断、删除、重命名、`sync/fsync` 和误拔后的错误处理均已完成；故障后的非原子元数据状态与离线修复边界见 [FAT32 写入进度](storage/fat32-write.md)。
- [x] 使用 VFAT 长目录项和 UTF-16LE/UTF-8 转换；按下述规则处理短名、大小写与冲突，并用 Linux 创建的镜像完成双向互操作验证。
- [x] 以 `mbedit`、`gptedit`、`mkfs.ext2` 和新增 `mkfs.fat32` 覆盖当前手工安装所需分区、BOOT/SYSTEM、ESP 的创建；工具职责与仍需单独安装的引导文件见 [磁盘布局](install/disk-layout.md)。现有工具已经使用字节型块设备接口，本轮无需引入 Parted 及其依赖。

完成标准：QEMU 中可对 FAT32 盘完成文件与目录的完整生命周期，重挂后数据可读；安装流程能明确生成 BIOS 和 UEFI 所需的分区及文件系统。FAT32 不作为本轮根分区。

FAT32 文件名规则：读写均支持 VFAT 长目录项，读取短目录项时解释 Windows 的主名/扩展名小写标志位。创建时可以对所有非全大写名称使用长目录项；不使用长目录项的短名则按需设置这两个标志位。长名始终配有唯一短名，读入时校验长名序号及短名校验和；查找和创建均避免大小写折叠后的名称冲突。实现前明确长名的 UTF-16LE 与用户路径编码转换，并核对 VFS 当前 `MAX_NAME` 和 `VFS_DIRENT_MAX_BYTES` 的容量。

## 6. 2038 时间边界与磁盘格式迁移

上述顺序完成后开展。这是开放的实现目标，不限制为小改动。允许扩大内核、用户 ABI、格式化和迁移工具的修改范围，也允许实现 ext4 的受限特性集；不把“支持 ext3 日志”当作解决时间问题的捷径。

先完成磁盘格式安全门：ext2 现在只接受本驱动理解的 superblock 特性，拒绝 extents、metadata checksum 等未实现特性；目录 inode 标记为 htree 索引或普通文件使用未实现的高位大小时也拒绝。当前镜像正常启动，双 CPU KVM 的不兼容特性注入由 `tests/ext2_feature_gate_qemu.py` 验证会停止挂载。扩展时间字段尚未启用。

磁盘时间范围、扩展 inode 格式、旧盘兼容与迁移路径见 [ext 文件时间迁移](storage/ext-time-migration.md)。`makeiso.sh` 的新 SYSTEM 和目标机 `mkfs.ext2 --ext-time` 都使用 256 字节 inode 与 `EXTRA_ISIZE`；旧 `mkfs.ext2` 仍生成 128 字节 inode。`tests/ext2_extended_time_qemu.py` 验证两种目标格式化路径、旧格式范围限制、负时间与 2038/2106 后时间的写入及重启读回、原始磁盘字段和 `e2fsck`；畸形扩展字段被拒绝。`e2fsck -fy` 还发现并促使修复了格式化器根目录 `..` 项缺失的类型字节，修复后检查无需再修改新卷。新 SYSTEM 的完整镜像已在双 CPU KVM 启动。实际旧盘文件迁移与真机安装未在本轮执行。

- [x] 清点内核计时、`stat`/`utimens` 等用户 ABI、newlib `time_t`、磁盘 inode 字段和安装工具的时间范围；用 2038 前后、负时间及重启后读取区分各层溢出点。
- [x] 比较方案并确定支持的磁盘格式：采用 ext2 块映射与 ext4 扩展 inode 时间字段，校验 superblock 特性、inode 大小及 `i_extra_isize`；仍拒绝 extents、日志、校验和等未实现特性。
- [x] 设计新盘创建、旧盘迁移及回退路径，说明旧版内核、现有磁盘和用户程序的兼容边界；目标机与宿主制盘及 `e2fsck` 使用同一特性子集。
- [x] 完成持久化扩展时间与 ABI 路径，在 QEMU/KVM 验证新旧格式、重启读回及畸形格式拒绝。

完成标准：受支持的新磁盘格式能将 2038 年以后的文件时间安全写入并在重启后读回；不支持的特性会明确拒绝，旧 ext2 磁盘不会被静默改写成不兼容格式。完整 ext4 支持不作为本项的必要条件。

已知边界：旧格式在时钟超过 2038 边界后不能挂载（尚无只读模式）；扩展 inode 只覆盖普通访问、修改和状态变更时间，不扩展 `dtime` 与 superblock 维护时间。大量文件的旧盘迁移、真机安装以及旧版内核读取新格式尚未验收。

## 暂缓

- ext3/ext4 完整支持：2038 项目可实现所需的 ext4 子集；日志事务、崩溃恢复及其他格式特性是否加入，以选定子集和数据安全边界为准，不预设必须完成整套 ext4。
- 调度器重构：先保留现有抢占和唤醒机制；发现可复现的延迟或吞吐瓶颈后再制定目标。
- AHCI/USB 性能基准与真机 UEFI/FAT32 验收：相应功能稳定后进行。
