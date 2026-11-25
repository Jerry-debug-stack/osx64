# 手动准备 GRUB 引导文件指南（适用于自制操作系统）

**out of date!!**
> 旧的手工记录。当前 8570p 自编译、安装第二只启动 U 盘的总纲在
> [安装文档](../docs/install/README.md)；实际 GRUB
> 构建产物和当前镜像布局以 [`toolchain/grub/README.md`](../toolchain/grub/README.md)
> 为准。下文的示例不能直接当作现行安装命令执行。

这是与 `deepseek` 讨论的构建 `boot.img` 与 `core.img` 的方法，作为自制系统安装器的参考。当前仓库的镜像制作仍由宿主 `makeiso.sh` 完成；任意目标盘的自动安装器仍未完成。当前布局只有独立的 BOOT 和 SYSTEM 分区。

当前已有用户态 `mkfs.ext2`、UUID 工具、POSIX 字节流的块设备文件接口和 sbase `dd`，内核按 UUID 挂载 SYSTEM。分区表创建仍由宿主工具完成，操作系统内的完整空盘安装器仍待实现。以下原始命令示例按 BIOS/MBR、512 字节逻辑扇区说明，4Kn 盘需要单独验证引导文件及扇区写入语义。

本文档描述如何从源码编译 GRUB，生成 `boot.img` 和定制的 `core.img`，并手动将其安装到磁盘上。该方法不依赖 `grub-install`。在 BIOS/MBR 启动链中，`boot.img` 只按预先记录的扇区位置加载 `core.img` 的首扇区；它不识别分区或文件系统。分区标识的搜索由已经运行、带有文件系统模块的 `core.img` 执行。原方案使用固定文件名让 core 搜索 BOOT 分区；若安装 U 盘和内置盘都带有此文件，搜索结果可能不是这次希望启动的分区。因此固定标识只适合单候选盘的实验；多盘安装应生成绑定目标 BOOT 文件系统 UUID 的 `core.img`，或先验证其它无歧义的选盘方法。

---

## 1. 环境准备

你需要一个 Linux 环境（物理机、虚拟机或 WSL），并安装必要的编译工具和依赖。

```bash
# 以 Debian/Ubuntu 为例
sudo apt update
sudo apt install build-essential autoconf automake bison flex git
```

---

## 2. 获取 GRUB 源码

从 GNU 官方仓库克隆 GRUB 2 源码：

```bash
git clone https://git.savannah.gnu.org/git/grub.git
cd grub
```

---

## 3. 配置与编译

为目标平台 i386-pc（传统 BIOS）进行配置并编译。

```bash
# 生成构建系统文件
./bootstrap

# 配置为 PC 平台（BIOS 模式）
./configure --with-platform=pc --target=i386-pc-linux-gnu --prefix=/absolute/tmp/path

# 编译
make
```

编译完成后，所需文件位于：
- `grub-core/boot.img` – 第一阶段引导代码（512 字节）
- `grub-core/` – 模块目录，包含所有 `.mod` 文件和 `grub-mkimage` 工具

---

## 4. 创建自定义分区标识文件

目标布局中第一分区单独作为 BOOT。假设它挂载在 `/mnt/boot`，标识放在**该分区的根目录**，而不是 SYSTEM 分区的 `/boot` 目录：

```bash
# 假设 BOOT 分区已挂载到 /mnt/boot
touch /mnt/boot/osx64-boot.marker
```

这时运行时路径是 `/boot/osx64-boot.marker`，但 GRUB 从 BOOT 分区根目录看见的是 `/osx64-boot.marker`。同名文件不能区分两只 osx64 启动盘；正式安装应优先按目标 BOOT UUID 构建专用 core 映像。

---

## 5. 编写 `load.cfg` 嵌入 `core.img`

到这一步 `boot.img` 已经把控制权交给 `core.img`。嵌入的 `load.cfg` 负责定位 BOOT 分区，再让 GRUB 从该分区读取 `grub.cfg` 和内核；它不决定内核运行后挂载哪个 SYSTEM 分区。创建一个名为 `load.cfg` 的文件，内容如下（根据你的实际分区布局调整路径）：

```bash
search --file /osx64-boot.marker --set=root
set prefix=($root)/grub
```

- 上例已经是独立 BOOT 分区。若沿用旧的单分区镜像，则改为：
  ```
  search --file /boot/my_os_name --set=root
  set prefix=($root)/boot/grub
  ```

固定文件名的 `search --file` 示例只用于单候选盘验证，core 中需要同时包含 `search` 与 `search_fs_file`。目标盘专用 `core.img` 应改用 `search --fs-uuid --set=root <BOOT_UUID>`，并在 core 中包含 `search` 与 `search_fs_uuid`；8570p 的安装已按此方式完成。

将 `load.cfg` 保存在工作目录（例如 GRUB 源码根目录）。

---

## 6. 生成定制的 `core.img`

使用 `grub-mkimage` 工具生成 `core.img`，并嵌入 `load.cfg`。确保包含必要的模块：磁盘访问、分区表、文件系统、正常模式、搜索、多引导等。

```bash
./grub-core/grub-mkimage -O i386-pc -o core.img -d ./grub-core/ \
    -c load.cfg biosdisk part_msdos ext2 configfile normal search search_fs_file search_fs_uuid multiboot all_video
```

参数说明：
- `-O i386-pc`：输出格式为传统 BIOS 平台
- `-o core.img`：输出文件名
- `-d ./grub-core/`：模块目录
- `-c load.cfg`：嵌入的配置文件（启动时自动执行）
- 模块列表：`biosdisk`（磁盘访问）、`part_msdos`（MBR 分区）、`ext2`（ext2/3/4 文件系统）、`configfile`（读取配置文件）、`normal`（正常模式菜单）、`search`（搜索命令）、`search_fs_file`（`search --file`）、`search_fs_uuid`（UUID 搜索）、`multiboot`（加载 Multiboot 内核）、`all_video`（视频输出）

---

## 7. 准备目标磁盘

假设目标磁盘为 `/dev/sdb`，且已创建 BOOT、SYSTEM 分区。将内核、`grub.cfg` 和标识文件复制到 BOOT 分区的根目录及 `grub/` 子目录；将用户程序复制到 SYSTEM。目标 `grub.cfg` 示例：

```
set timeout=1
set default=0

menuentry "My OS" {
    insmod all_video
    multiboot /kernel.elf root=UUID=<SYSTEM_UUID>
    boot
}
```

**注意**：`/kernel.elf` 是相对于 GRUB 选中的 BOOT 分区根目录的路径；内核解析 `root=UUID=` 并挂载 SYSTEM。用户程序升级只改 SYSTEM 中约定的版本目录和选择记录。

---

## 8. 将引导文件写入磁盘

### 8.1 计算 `core.img` 占用的扇区数

```bash
size=$(stat -c %s core.img)
sectors=$(( (size + 511) / 512 ))
echo "core.img 占用 $sectors 个扇区"
```

### 8.2 确定第一个分区的起始扇区

使用 `fdisk` 查看分区信息：

```bash
fdisk -l /dev/sdb
```

记下第一个分区的 **Start** 值（例如 2048）。确保 `core.img` 的扇区数 ≤ Start - 1（即 MBR 后的间隙足够）。

### 8.3 将 `core.img` 写入保留扇区

从扇区 1 开始写入（假设间隙足够）：

```bash
sudo dd if=core.img of=/dev/sdb bs=512 seek=1 count=$sectors conv=notrunc
```

如果从已经启动的 osx64 内执行，sbase `dd` 的块设备接口现在按 POSIX 字节流工作：

```sh
# MBR：只写前 440 字节，保留 446..511 分区表。
# GRUB 工具包须包含与 core.img 兼容的 boot.img 和模块；目标机工具包安装在 /opt/osx64-grub/2.16。
GRUB_KIT=/opt/osx64-grub/2.16
dd if="$GRUB_KIT/boot.img" of=/dev/sdb bs=440 count=1 conv=notrunc

# core.img：从扇区 1 开始。
# count = ceil(core_size / 512)，例如 159844 字节 -> 313。
dd if=/root/core.img of=/dev/sdb bs=512 seek=1 count=313 conv=notrunc
```

`sbase dd` 的 `bs=1` 虽然语义正确，但会触发逐字节 read-modify-write，安装应使用上面的块大小。

### 8.4 修改 `boot.img` 中的扇区指针

`boot.img` 中偏移 `0x5C`（92 字节）处的 4 字节小端整数保存了 `core.img` 的起始扇区号。默认生成的 `core.img` 起始扇区为 1，但需要确认。

如果 `core.img` 确实从扇区 1 开始，则修改 `boot.img` 将该值设为 1：

```bash
cp grub-core/boot.img boot.mod.img
printf '\x01\x00\x00\x00' | dd of=boot.mod.img bs=1 seek=92 count=4 conv=notrunc
```

如果起始扇区不是 1，则将 `\x01\x00\x00\x00` 替换为对应的 4 字节小端值（例如扇区 2 则为 `\x02\x00\x00\x00`）。

### 8.5 备份原 MBR 的分区表

```bash
sudo dd if=/dev/sdb of=orig_partition_table.bin bs=1 skip=446 count=64
```

### 8.6 写入修改后的 `boot.img` 到 MBR

```bash
# 写入前 440 字节
sudo dd if=boot.mod.img of=/dev/sdb bs=1 count=440 conv=notrunc

# 分区表未被前 440 字节写入覆盖；备份仅供异常恢复。
```

**注意**：MBR 最后两字节（`55 AA`）通常保持不变，无需额外操作。

---

## 9. 验证与测试

- 重启并从目标磁盘启动，应直接进入 GRUB 菜单。
- 如果进入命令行，手动执行 `set` 查看 `root` 和 `prefix` 是否正确；在新 BOOT 分区布局下执行 `ls /kernel.elf` 检查文件是否可读。
- 若仍无法启动，检查 `load.cfg` 中的搜索路径与 BOOT 分区内的实际位置是否一致；若同时连接安装 U 盘和目标盘，先排除固定标识选错分区。

---

## 10. 集成到自制系统

将生成的 `boot.img`、`core.img` 以及 `grub-mkimage` 工具（可选）复制到你的自制系统环境中。在安装程序中，重复上述写入步骤即可实现 GRUB 的自动化安装。

---

## 注意事项

- 整个过程中，**切勿覆盖目标磁盘的分区表**（偏移 446～509）。写入 MBR 时只写前 440 字节，随后读回确认分区表与 `55 AA` 签名仍正确。
- 确保 `core.img` 嵌入的模块足够你的需求。如果需要其他功能（如 `gpt` 支持、其他文件系统），在生成时添加相应模块。
- 自定义标识文件的路径必须与 `load.cfg` 中的搜索路径一致。独立 BOOT 分区使用分区内的 `/osx64-boot.marker`，不是内核运行时的 `/boot/osx64-boot.marker`。
- 仓库内预制的 `boot.img`、`core.img` 不能仅凭文件名认定为适用于任何目标盘；写入前须验证配对关系、嵌入配置、扇区长度和分区前间隙。

---

8570p 已手动完成分区、格式化、复制、引导安装和读回验证。字节流块设备接口和 sbase `dd` 写 MBR/core 已在测试盘验证；下一步是把已验证步骤整理成能检查目标盘、处理新盘 MBR 的原生安装器。
