# 4. 用 8570p 自编产物安装第二只 U 盘

本阶段从[第三阶段](03-build-on-target.md)的
`/root/osx64-src/` 读取自编系统、SDK 和开发机预编的 GRUB 工具包，并沿用[第二阶段](02-install-from-installer.md)
的手工分区、格式化、生成 UUID、GRUB core 和写入 MBR 的顺序。目标是另一只可清空的
512 字节逻辑扇区 U 盘；源码 U 盘、系统内置盘和目标 U 盘
必须按型号、序列号、容量分别识别，不能按 `/dev/sdX` 猜测。
目标盘的全部原有数据将被覆盖。

## 输入与落点

| 目标仓库中的输入 | 第二只 U 盘上的位置 |
| --- | --- |
| `target/stage/<配置>/default/image-layout/boot/` | BOOT 分区根目录；菜单使用目标 SYSTEM UUID |
| `target/stage/<配置>/default/image-layout/system/os/fallback/` | SYSTEM `/os/fallback/` |
| 同次构建的 `kernel.elf` | BOOT `/kernels/fallback/kernel.elf`，SYSTEM `/os/fallback/kernel.elf` |
| 源码包内 `target/toolchain/grub/2.16/boot.img` | 整盘 MBR 前 440 字节 |
| 按目标 BOOT UUID 生成的 `core.img` | 整盘 LBA 1 起的嵌入区 |
| `sdk/root/opt/osx64-sdk/<版本>/` | SYSTEM `/opt/osx64-sdk/<版本>/` |
| 源码包内 `target/toolchain/grub/2.16/` | SYSTEM `/opt/osx64-grub/2.16/` |

分区与运行时目录的完整协议见[磁盘布局](disk-layout.md)。
先确认目标盘未挂载且没有打开的分区文件，建立新的 MBR、活动
BOOT ext2、SYSTEM ext2 和不与其他盘重复的 UUID。复制时
保留权限及符号链接；依据新 UUID 重写目标 GRUB 菜单，生成
同源 core，并检查引导代码、嵌入区长度和分区表边界。
同步后检查错误、卸载、确认设备安全离线。

## 沿用第二阶段时替换的来源

先用 `lsblk -i` 核对**目标 U 盘整盘**，不要沿用第二阶段示例里的
`TARGET_NAME=sda`；当前内置 AHCI 盘也是 `sda`。分区几何、ext2
块大小、`mkcore` 的扇区检查以及最后两个 `dd` 的写入顺序可照第二阶段。
第二阶段的 `INSTALLER_NAME`、`INSTALLER_BOOT`、`INSTALLER_SYSTEM`
及其 UUID 校验不适用于这里：构建产物位于当前内置盘的源码目录。
源文件改用本次构建和解包的产物：

```sh
cd /root/osx64-src
STAGE=$(make -s target-stage-path)
SDK_DIR=/root/osx64-src/sdk/root/opt/osx64-sdk/v3
GRUB_KIT=/root/osx64-src/target/toolchain/grub/2.16
test -f "$STAGE/boot/kernels/fallback/kernel.elf"
test -f "$STAGE/system/os/fallback/bin/sh"
test -x "$SDK_DIR/bin/gcc"
test -x "$GRUB_KIT/bin/grub-mkimage"
test -f "$GRUB_KIT/boot.img"

# 在第二阶段创建并挂载 BOOT_MNT、SYSTEM_MNT 后：
cp -a "$STAGE/boot/." "$BOOT_MNT/"
cp -a "$STAGE/system/os/fallback/." "$SYSTEM_MNT/os/fallback/"
mkdir -p "$SYSTEM_MNT/opt/osx64-sdk" "$SYSTEM_MNT/opt/osx64-grub"
cp -a "$SDK_DIR" "$SYSTEM_MNT/opt/osx64-sdk/v3"
ln -s v3 "$SYSTEM_MNT/opt/osx64-sdk/current"
cp -a "$GRUB_KIT" "$SYSTEM_MNT/opt/osx64-grub/2.16"
cp -a /persist/local/. "$SYSTEM_MNT/local/"
printf 'set os_release=fallback\n' > "$BOOT_MNT/boot.cfg"
```

第二阶段的 `SOURCE_SYSTEM_UUID=$(uuid_read "$INSTALLER_SYSTEM")`
**不能照搬**。先查看 `$STAGE/boot/grub/grub.cfg` 中的 `root=UUID=`，
把它记为 `SOURCE_SYSTEM_UUID`；用第二阶段的 `sed` 命令从这个暂存菜单
生成目标 BOOT 菜单，将其替换为**新目标 U 盘**的 `SYSTEM_UUID`。
`GRUB_KIT` 是源码包携带的开发机预编工具包，尚未安装到当前运行系统的
`/opt/osx64-grub/2.16`。因此不调用第二阶段使用的已安装 `mkcore`；
在目标 BOOT UUID 已确定、菜单已按目标 SYSTEM UUID 改好之后，直接用
工具包内的 `grub-mkimage` 生成专属 core：

```sh
CORE=/tmp/target-core.img
CORE_CFG=/tmp/target-core.cfg
printf 'search --fs-uuid --set=root %s\nset prefix=($root)/grub\nnormal\n' \
    "$BOOT_UUID" > "$CORE_CFG"
"$GRUB_KIT/bin/grub-mkimage" -O i386-pc -d "$GRUB_KIT/i386-pc" \
    -p /grub -c "$CORE_CFG" -o "$CORE" \
    biosdisk part_msdos ext2 search search_fs_uuid normal configfile \
    multiboot all_video
```

随后照第二阶段检查 `CORE` 大小、首扇区指针及嵌入区容量，并用
`$GRUB_KIT/boot.img` 和 `$CORE` 完成同步、卸载和整盘引导区写入。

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
GRUB 写入和错误处理串成可靠的一键安装流程。手工操作可按上文
复用第二阶段。现有
`makeiso.sh` 是 Linux 宿主脚本，不能在 8570p 上执行；
把宿主预制镜像直接 `dd` 到 U 盘也不能验收“目标机自编并安装”。
目标机安装器完成后，本页才能补上逐条可执行命令。
