# 2. 从安装 U 盘安装内置盘

本页从[第一阶段](01-installer-image.md)制成的安装 U 盘启动，在 **osx64
目标机上**手工安装内置 AHCI 盘。它创建自己的 MBR、BOOT 和 SYSTEM
文件系统，复制安装盘的系统及 SDK，并生成绑定新 BOOT UUID 的 GRUB
core。内置盘原有分区和数据会被覆盖。没有自动选盘程序；**先核对设备，
再执行每一步**。本流程限 Legacy BIOS、512 字节逻辑扇区、容量不超过
MBR 32 位 LBA 范围的磁盘；4Kn 和 UEFI 不在本页范围内。

重新安装时，目标盘上原有的用户服务配置不会随系统程序复制：
`/etc/services/user/` 中的 `.service` 和 `.enabled` 文件都在持久
SYSTEM 分区。若要沿用，请在格式化目标盘前把它们保存到安装盘或
另一块盘；相关服务的自定义可执行文件也要一并保存。

以下命令在安装盘的系统中执行。图形、串口或 SSH 默认启动的是
`osh`；先输入 `sh` 进入 `/bin/sh`，以使用变量和算术展开。每一步
失败都停下检查，不继续格式化或写引导区。需要能工作的新版
`mbedit`（块设备按字节读写）、`mkfs.ext2` 和安装盘自带的
`/opt/osx64-grub/2.16/`。旧安装镜像不包含这些修正时，应先按
[第一阶段](01-installer-image.md)重新制作安装盘，或先更新这两个程序。

## 1. 识别安装盘和目标盘

```sh
lsblk
lsblk -i
cat /boot/osx64-boot.marker
ls /opt/osx64-sdk/current/bin/gcc
ls /opt/osx64-grub/2.16/bin/mkcore
ls /opt/osx64-grub/2.16/boot.img
```

`lsblk` 给出逻辑扇区字节数与扇区数；`lsblk -i` 给出总线、型号和
序列号。对照这些信息，辨认正在提供 `/boot`、`/` 的安装
U 盘和要清空的 AHCI 整盘。下例中的 `sda`、`sdb` **只是示意**，
必须按实际输出改写；后续全部通过变量引用它们。目标盘的分区
不能被挂载或被其他程序打开。

```sh
TARGET_NAME=sda
INSTALLER_NAME=sdb
DISK=/dev/$TARGET_NAME
BOOT_PART=${DISK}1
SYSTEM_PART=${DISK}2
INSTALLER_BOOT=/dev/${INSTALLER_NAME}1
INSTALLER_SYSTEM=/dev/${INSTALLER_NAME}2
uuid_read "$INSTALLER_BOOT"
uuid_read "$INSTALLER_SYSTEM"
cat /boot/grub/grub.cfg
SOURCE_SYSTEM_UUID=$(uuid_read "$INSTALLER_SYSTEM")
grep -F "root=UUID=$SOURCE_SYSTEM_UUID" /boot/grub/grub.cfg
```

安装盘 SYSTEM UUID 应与当前 GRUB 菜单中的 `root=UUID=` 一致。
重新核对 `DISK` 是**内置整盘**、`BOOT_PART` 与 `SYSTEM_PART` 是它的
分区，且它们都不是安装盘。以下示例把分区 1 设为活动 BOOT，
分区 2 设为 SYSTEM；分区 1 之前和磁盘末尾各留 1 MiB。

```sh
LOGICAL_BYTES=$(cat /sys/block/$TARGET_NAME/logical_block_bytes)
TOTAL_SECTORS=$(cat /sys/block/$TARGET_NAME/blocks)
test "$LOGICAL_BYTES" -eq 512
test "$TOTAL_SECTORS" -ge 4194304
test "$TOTAL_SECTORS" -le 4294967295
SYSTEM_SECTORS=$((TOTAL_SECTORS - 67584 - 2048))
printf 'target=%s total=%s BOOT=2048+65536 SYSTEM=67584+%s\n' \
    "$DISK" "$TOTAL_SECTORS" "$SYSTEM_SECTORS"
```

任一 `test` 失败就停止。2 GiB 下限用于容纳安装盘里的完整 SDK。
本布局中 BOOT 从 LBA 2048 开始、占
65536 扇区（32 MiB）；SYSTEM 从 LBA 67584 开始，占刚算出的
`SYSTEM_SECTORS`。LBA 1–2047 留给 GRUB core，不能建立分区。

## 2. 建 MBR 和两个分区

运行 `mbedit "$DISK"`。它会显示原有四项分区表；没有 `55 aa`
签名时会提示，但仍允许创建新表。按下列内容逐行输入，
`<SYSTEM_SECTORS>` 换成上一步打印的**十进制数**。旧盘的第 3、4
项也要清除，避免留下旧分区。最后用 `p` 检查，确认无误后才输入
`w`；`q` 可不保存退出。

```text
t 1 0x83
b 1 1
s 1 2048
c 1 65536
t 2 0x83
b 2 0
s 2 67584
c 2 <SYSTEM_SECTORS>
t 3 0
b 3 0
s 3 0
c 3 0
t 4 0
b 4 0
s 4 0
c 4 0
p
w
```

`w` 会写 MBR 并请求内核重新扫描该盘。若提示分区重扫失败，
先不要格式化：保持安装 U 盘启动，重启后重新识别目标盘与两项
分区，再从下一步继续。此处还没有写入 GRUB 引导代码。

## 3. 格式化并记录 UUID

确认 `lsblk` 已显示目标盘的两个新分区。`mkfs.ext2` 是交互式的；
第一条命令的块大小输入 `1024`，第二条输入 `4096`。格式化可能
较久，程序会报告阶段和 inode 表清零进度。
SYSTEM 使用 `--ext-time` 建立 256 字节 inode 和扩展时间字段；BOOT
仍用旧格式，供 BIOS GRUB 读取。旧内核不应挂载新 SYSTEM。

```sh
lsblk
mkfs.ext2 "$BOOT_PART"
mkfs.ext2 --ext-time "$SYSTEM_PART"
BOOT_UUID=$(uuid_read "$BOOT_PART")
SYSTEM_UUID=$(uuid_read "$SYSTEM_PART")
printf 'BOOT=%s\nSYSTEM=%s\nSOURCE_SYSTEM=%s\n' \
    "$BOOT_UUID" "$SYSTEM_UUID" "$SOURCE_SYSTEM_UUID"
test "$SYSTEM_UUID" != "$SOURCE_SYSTEM_UUID"
test "$BOOT_UUID" != "$(uuid_read "$INSTALLER_BOOT")"
```

两个 UUID 都来自**新文件系统**。BOOT UUID 将嵌进目标盘自己的
`core.img`；SYSTEM UUID 将写进目标盘的 `grub.cfg`，供内核挂载根盘。
不能复制安装 U 盘的 core 或沿用安装盘 UUID。

## 4. 建目录、复制文件并生成菜单

目标分区必须挂在新的暂存目录，不能覆盖正在使用的 `/boot` 或
根目录 `/`。先建挂载点，再分别挂载：

```sh
BOOT_MNT=/mnt/install-boot
SYSTEM_MNT=/mnt/install-system
mkdir -p "$BOOT_MNT" "$SYSTEM_MNT"
mount "$BOOT_PART" "$BOOT_MNT"
mount "$SYSTEM_PART" "$SYSTEM_MNT"
mkdir -p "$BOOT_MNT/grub" "$BOOT_MNT/kernels/fallback"
mkdir -p "$SYSTEM_MNT/os/fallback" "$SYSTEM_MNT/etc" \
    "$SYSTEM_MNT/var" "$SYSTEM_MNT/home/root" "$SYSTEM_MNT/opt" \
    "$SYSTEM_MNT/local/bin" "$SYSTEM_MNT/local/lib"
```

BOOT 分区需要三个启动文件位置：根目录的标识和 `boot.cfg`、
`grub/grub.cfg`、`kernels/fallback/kernel.elf`。SYSTEM 分区的
`os/fallback/` 是用户程序版本，`opt/` 保存 SDK 和以后再制盘用的
GRUB 工具。`etc/`、`var/`、`home/root/`、`local/` 是持久目录。
运行时 `/run/os`、`/bin` 等链接由系统启动时建立；`/etc` 则是
SYSTEM 上的持久目录。**不要**在目标 SYSTEM 根目录手工造这些链接。

```sh
cp /boot/osx64-boot.marker "$BOOT_MNT/osx64-boot.marker"
cp /boot/kernels/fallback/kernel.elf "$BOOT_MNT/kernels/fallback/kernel.elf"
printf 'set os_release=fallback\n' > "$BOOT_MNT/boot.cfg"
cp -a /os/fallback/. "$SYSTEM_MNT/os/fallback/"
cp -a /opt/osx64-sdk "$SYSTEM_MNT/opt/"
cp -a /opt/osx64-grub "$SYSTEM_MNT/opt/"
cp -a /local/. "$SYSTEM_MNT/local/"
```

持久 `/etc`、`/var` 和 `/home/root` 从空目录开始，以免把安装盘的
SSH 主机私钥、日志与个人文件复制到内置盘。`cp -a` 保留 SDK
和 `local/` 内的符号链接。SYSTEM 的 `os/fallback/kernel.elf`
由上面的版本目录复制一并带入。

系统自带的服务定义已随 `os/fallback/` 复制；用户自建服务在持久
`/etc/services/user/`，不会自动进入新 SYSTEM。若要沿用安装盘上
的用户服务，可在卸载目标 SYSTEM 之前复制定义和启用标记：

```sh
if [ -d /etc/services/user ]; then
    mkdir -p "$SYSTEM_MNT/etc/services/user"
    cp -a /etc/services/user/. "$SYSTEM_MNT/etc/services/user/"
fi
```

若服务来自被重装的旧目标盘，应改从格式化前保存的副本复制。
`/etc/services/manager.conf` 如有自定义设置也须单独复制；服务
引用的程序和数据文件须放到新盘对应位置。`/var/log/service-manager/`
只是旧日志，不必为启动服务而复制。

安装盘菜单的 `root=UUID=` 指向安装盘 SYSTEM。把**所有**该 UUID
改成新 SYSTEM UUID，生成目标 BOOT 的菜单；`boot.cfg` 已选择
fallback，因此首次启动使用刚复制的内核和用户程序。

```sh
grep -F "root=UUID=$SOURCE_SYSTEM_UUID" /boot/grub/grub.cfg
sed "s/$SOURCE_SYSTEM_UUID/$SYSTEM_UUID/g" /boot/grub/grub.cfg \
    > "$BOOT_MNT/grub/grub.cfg"
grep -F "root=UUID=$SYSTEM_UUID" "$BOOT_MNT/grub/grub.cfg"
cat "$BOOT_MNT/grub/grub.cfg"
```

检查选中项与 fallback 项均指向新 SYSTEM UUID，且内核路径是
`/kernels/fallback/kernel.elf` 或菜单中的同版本路径。若源菜单
没有预期 UUID，停下来检查，不要继续写引导区。

## 5. 生成并安装这块盘的 GRUB core

安装盘的 `/opt/osx64-grub/2.16/boot.img` 是 512 字节 BIOS
首阶段代码，`i386-pc/` 是同次构建的模块，`bin/grub-mkimage`
是目标机可执行的映像生成器。`bin/mkcore` 调用它，把以下配置
和 `biosdisk`、`part_msdos`、`ext2`、`search_fs_uuid`、`normal`、
`configfile`、`test`、`multiboot`、`all_video` 等模块放进新 core：

```text
search --fs-uuid --set=root <BOOT_UUID>
set prefix=($root)/grub
normal
```

生成文件放在安装盘运行时的 `/tmp`，**不复制进 BOOT 分区**：

```sh
GRUB_KIT=/opt/osx64-grub/2.16
CORE=/tmp/internal-core.img
"$GRUB_KIT/bin/mkcore" "$BOOT_UUID" "$CORE"
CORE_BYTES=$(wc -c < "$CORE")
printf 'core bytes=%s; embedding capacity=%s\n' "$CORE_BYTES" 1048064
test "$CORE_BYTES" -ge 512
test "$CORE_BYTES" -le 1048064
```

`boot.img` 内的首扇区指针应为 LBA 1；`core.img` 自带的后续
扇区块表应从 LBA 2 开始，数量等于剩余字节向上取整后的扇区数。
用安装盘自带的 `od` 检查同源工具包的这三个值。这里的
`-t u` 读取 4 字节无符号整数；8 字节 LBA 分成低、高两个
4 字节读取，避免安装盘当前 `od` 对 `-t u8` 的解析问题：

```sh
BOOT_START=$(od -A n -t u -j 92 -N 4 "$GRUB_KIT/boot.img" | tr -d '[:space:]')
CORE_START_LO=$(od -A n -t u -j 500 -N 4 "$CORE" | tr -d '[:space:]')
CORE_START_HI=$(od -A n -t u -j 504 -N 4 "$CORE" | tr -d '[:space:]')
CORE_SECTORS=$(od -A n -d -j 508 -N 2 "$CORE" | tr -d '[:space:]')
EXPECTED_SECTORS=$(((CORE_BYTES - 512 + 511) / 512))
printf 'boot LBA=%s; core continuation LBA low=%s high=%s; sectors=%s expected=%s\n' \
    "$BOOT_START" "$CORE_START_LO" "$CORE_START_HI" \
    "$CORE_SECTORS" "$EXPECTED_SECTORS"
test "$BOOT_START" -eq 1
test "$CORE_START_LO" -eq 2
test "$CORE_START_HI" -eq 0
test "$CORE_SECTORS" -eq "$EXPECTED_SECTORS"
```

这些检查和 `mkcore` 任何一步失败都停下；不能拿安装盘现成的
core 顶替，因为它搜索的是安装盘 BOOT UUID。

## 6. 同步、卸载并写整盘引导区

先确认 BOOT/SYSTEM 文件已到位，再同步并卸载**目标挂载点**。
不要卸载安装盘自身的 `/boot` 或根目录 `/`。

```sh
ls "$BOOT_MNT/grub/grub.cfg" "$BOOT_MNT/kernels/fallback/kernel.elf"
ls "$SYSTEM_MNT/os/fallback/bin/sh" \
   "$SYSTEM_MNT/opt/osx64-sdk/current/bin/gcc" \
   "$SYSTEM_MNT/opt/osx64-grub/2.16/bin/mkcore"
sync
umount "$BOOT_MNT"
umount "$SYSTEM_MNT"
```

最后写**整盘** `$DISK`，不是 `$BOOT_PART`：core 从 LBA 1
开始；`boot.img` 仅写 MBR 的前 440 字节，保留 `mbedit` 写的
磁盘标识、分区表及 `55 aa`。`conv=notrunc` 防止 `dd` 尝试截断
目标；这里的 `seek=1` 在 `bs=512` 下恰好是 512 字节偏移。

```sh
dd if="$CORE" of="$DISK" bs=512 seek=1 conv=notrunc
dd if="$GRUB_KIT/boot.img" of="$DISK" bs=440 count=1 conv=notrunc
sync
```

至此 BOOT 中的 `/grub/grub.cfg` 与 `/kernels/...`、SYSTEM 中的
`/os/fallback/...`，以及整盘 MBR 与嵌入区，分别处于正确位置。

## 7. 从内置盘启动

关机后拔掉安装 U 盘，从 BIOS 的 Legacy 内置硬盘项启动。
启动后用 `lsblk`、`lsblk -i`、`uuid_read` 核对 SYSTEM UUID，
并检查 `/boot/osx64-boot.marker`、`/run/os/bin/sh`、
`/opt/osx64-sdk/current/bin/gcc`。内置盘初次启动没有安装盘的
SSH 主机密钥；如需 SSH，在新系统运行一次 `ssh-keygen`，再把
客户端公钥放到 `/etc/ssh/authorized_keys`，见
[SSH 说明](../../usr/ssh/README.md)。接着进入
[第三阶段](03-build-on-target.md)。

本页是**手工安装步骤**。尚无单条命令自动完成识别、分区、
格式化、复制、引导区写入和失败回滚；目标机原生 `mkcore` 与
这条整盘操作链仍须在实际安装时验收。运行中任何阶段报错，都不要
跳过检查直接进入下一阶段。
