# FAT32 读取与格式校验

FAT32 通过 MBR 类型 `0x0b`、`0x0c` 或 GPT EFI System 类型分区挂载。挂载时验证 FAT32 BPB、分区范围、FAT 容量和根簇；不会因分区类型匹配就跳过文件系统检查。文件、目录、长文件名读取均走现有 VFS 和块缓存。写入能力与错误边界见 [FAT32 写入进度](fat32-write.md)。

目录迭代按簇链前进，并在打开的目录 fd 中保存位置。检测超出卷范围、保留/坏簇、短链和循环链；损坏的长目录项序号或短名校验和会报格式错误。VFAT UTF-16LE 名称解码成 UTF-8，支持合法代理项组合；UTF-8 名称超过 VFS 的 255 字节上限会报名称过长。短名按 Windows 的主名/扩展名小写标志位显示。

边界：短名中的非 ASCII 字符依赖卷的 OEM 代码页；尚未引入代码页选择，因此无长名可用时会报编码错误。当前查找使用固定的 Unicode 简单大写表，不做完整多字符大小写展开。扇区大小必须与块设备报告的逻辑扇区相同。FAT32 不作为根文件系统。

独立 QEMU 回归（不接入主 Makefile，宿主需要 `mkfs.fat`、`mtools`、`sgdisk`、`qemu-img` 与 QEMU/KVM）：

```sh
python3 tests/fat32_read_qemu.py --image target/images/<构建配置>/default/hdd.img
```

脚本生成临时 MBR/GPT FAT32 镜像，并验证读取、复制、中文名称、多簇文件，以及损坏的簇链、长名校验和和 BPB 被拒绝。镜像由 Linux `mkfs.fat` 和 `mtools` 创建；osx64 创建或修改的文件再由 Linux `fsck.fat` 和 `mtools` 检查。本轮以这些双向互操作测试验收；下面的 Windows 镜像测试是可选的额外交叉验证。

Windows 样本可用管理员命令提示符中的 `diskpart` 创建固定大小 VHD。以下命令
只操作新建的 `C:\fat32-test.vhd`，盘符 `R:` 必须先确认空闲：

```text
create vdisk file=C:\fat32-test.vhd maximum=256 type=fixed
select vdisk file=C:\fat32-test.vhd
attach vdisk
create partition primary
format fs=fat32 quick label=FAT32TEST
assign letter=R
exit
```

然后在 Windows PowerShell 写入两个样本文件：

```powershell
[IO.File]::WriteAllText('R:\WINTEST.TXT', 'WINDOWS_FAT32_PASS', [Text.Encoding]::ASCII)
[IO.File]::WriteAllText('R:\中文文件.txt', 'WINDOWS_UTF8_PASS', [Text.Encoding]::ASCII)
```

在 `diskpart` 中 `select vdisk file=C:\fat32-test.vhd`、`detach vdisk` 后，
把 VHD 复制到开发机。转换成原始整盘镜像，再运行互操作测试：

```sh
qemu-img convert -f vpc -O raw fat32-test.vhd fat32-test.raw
python3 tests/fat32_windows_fixture_qemu.py --image target/images/<构建配置>/default/hdd.img --fixture fat32-test.raw
```

脚本也接受 64 MiB 至 1 GiB、512 字节逻辑扇区的原始 FAT32 分区镜像，
或只含一个 FAT32 分区的 MBR 整盘镜像。[微软的 DiskPart 文档](https://learn.microsoft.com/en-us/windows-server/administration/windows-commands/diskpart)
介绍 VHD 创建、附加及 FAT32 格式化操作。

脚本不改原始镜像；它在临时 QEMU 叠加盘中读两种名称并写一个文件，随后由
宿主 `fsck.fat` 和 `mtools` 检查。该脚本已用 Linux 创建的镜像验证流程；
尚未运行真正由 Windows 格式化的样本。
