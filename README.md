# 一个简易的IA32e(64位)多核操作系统的实现  

## 构建与串口调试

`make` 生成带 GRUB 和 ext2 分区的 raw 硬盘镜像 `target/images/<配置>/default/hdd.img`；内核 ELF 在 `target/build/<配置>/kernel/kernel.elf`。`usr/pkglist` 登记可构建包，`usr/presets/default.mk` 选择正常镜像中的包。`make run` 同时打开图形窗口和 COM1 终端；`make run_headless` 只用当前终端连接 COM1 的独立 shell，可直接输入命令。图形键盘使用 PTY 0–7（Alt+F1 至 Alt+F8），串口使用 PTY 8，输入和 shell 输出互不混用。显存初始化后的启动日志会同时写到 COM1 和图形终端 0 的缓冲区，图形服务完成首次切屏后停止复制；内核诊断仍会输出到 COM1。两个目标都会先增量构建镜像。

8570p 真机开发所用的主机 PXE、DHCP/TFTP 与外网转发入口在 [host/8570p/README.md](host/8570p/README.md)。

shell 内建命令只处理当前 shell 的状态：`cd`、`setname`、`path` 和 `exit`。`usr/devmgr` 安装 `mount`、`umount`、`uuid_read`、`uuid_write`；`usr/usb` 安装 `usb`，通过 `usb scan` 扫描新接入的设备，通过 `usb unplug /dev/sdX` 安全离线未挂载的 USB 盘；`usr/base` 安装 `sync`、`truncate`、`reboot`、`poweroff` 等基础命令。这些程序由 shell 通过 PATH 启动。`uuid_read` 可读取已挂载分区的 UUID，`uuid_write` 只允许修改未挂载分区。

用户虚拟地址布局由 `usr/include/user_layout.h` 共享：ELF 位于 `0x400000000000` 以下，堆从该地址起至 `0x700000000000`，其上至 `0x800000000000` 为可按需增长的栈区域。缺页处理只给堆/栈区域的数据页分配并清零新页。用户程序编译只需搜索 `usr/include`；双方共用的头文件在内核 `include` 中有同名符号链接，内核仍只搜索 `include`。

当前 ELF 装载器接受静态 x86-64 `ET_EXEC` 文件，程序头最多 128 个，装载段内存总量最多 64 MiB；需要解释器或动态链接的 ELF 会被拒绝。

图形终端目前要求 GRUB 提供至少 800×600 的 32 位 RGB 模式；实际显存行距由 Multiboot 信息决定，模式不兼容时错误会写到 COM1。

## 操作系统
### 前言  
想做一个可以操控AHCI，支持FAT32文件系统的多核OS，主要目标就是实现内核内存分配，进程调度，硬件管理以及最重要的VFS  
当然，再此基础上希望完善父子进程，管道和TTY相关的内容  
比较远期的想法是完善一套编译工具链，能够编译一些应用程序 ~~能够自己编译自己(我也很想这样，但是太难了，如果能够移植gcc的话)~~  
***
### 任务列表
- [x] 初始化工程
    - [x] 进入64位保护模式
      - [x] ld链接器语法
      - [x] multiboot标准
      - [x] 制作一个可以启动的程序
      - [x] 分页
      - [x] 模式切换
    - [x] 开始使用C语言
      - [x] 重写linker.ld,让我们的其余内核程序加载到高地址
      - [x] 从低地址跳转到高地址再跳转到内核
- [x] 内存管理
    - [x] 获取multiboot信息表
      - [x] 构建物理区域内存池
    - [x] 按页分配内存
      - [x] 引用计数的设计
      - [x] physic_page_alloc decreasze_reference_page_4k add_reference_4k
      - [x] alloc free物理连续的内存页
    - [x] 页表
      - [x] 创建页表中的一个4k页
      - [x] 回收页表中的一个4k页
      - [x] 创建页表中的一个2M页(这玩意只有内核映射会用到，且不用返还内存)
      - [x] 地址空间的划分
    - [x] arena分配器
      - [x] 初始化arena区域
      - [x] 小型arena区域
      - [x] 中型arena区域
    - [x] 堆分配器
      - [x] 堆初始化
      - [x] 堆中分配
      - [x] 堆中放回
- [x] VGA简单显示初步
    - [x] 获取VGA信息
    - [x] 简单的清屏幕，输出，定位，换行，换页的处理
    - [x] printf
- [x] 保护模式高级
    - [x] 重建GDT
    - [x] 中断与异常处理程序
    - [x] 重建IDT
- [x] APIC中断控制器与IOAPIC
    - [x] PCI总线初步(只是为了获取APIC寄存器地址)
    - [x] Local APIC
    - [x] IOAPIC
    - [x] 时钟滴答声
    - [x] 键盘驱动初步
    - [x] 让其他核不再睡眠
        - [x] 查找madt,建立映射
            - [x] 查找madt
            - [x] 逻辑apic表(对于核数不多,可以线性查找,多了就二分查找)
        - [x] 其他核心的启动程序
        - [x] IPI消息
        - [x] 有序初始化它们的GDT与IDT
        - [x] prevent fault
- [x] 进程调度器初步
    - [x] 设计进程结构和PCB
    - [x] 尝试一次进程切换
    - [x] 构建一个列表，按照顺序进行切换
        - [x] 锁
    - [x] 多核心下的进程切换
        - [x] 分发时钟中断
        - [x] 多核切换
    - [x] 简单timer
        - [x] 核心本地的timer列表
        - [x] 系统调用
    - [x] 进程sleep
    - [x] 多核心下的负载均衡
        - [x] 时钟的迁移和进程的迁移
        - [x] 简单的负载均衡算法
    - [x] 进程exit
- [x] PCI总线
    - [x] PCI设备树
    - [x] AHCI硬盘驱动初步
      - [x] Detect一个AHCI
      - [x] AHCI读写
    - [x] BLOCK层
- [x] 用户进程
    - [x] 跑起来一个用户进程
      - [x] 从硬盘上加载
    - [x] 进程fork(推迟,需要用户进程)
    - [x] 用户进程的内存空间
- [x] 文件系统
    - [x] 选择一个我们想要的文件系统
    - [x] VFS结构设计
      - [x] VFS节点结构
      - [x] VFS锁结构
    - [x] VFS功能实现  
- [x] 终端与伪终端
    - [x] 单个tty的键盘输入
    - [x] 多tty
- [ ] advanced Hardware
    - [x] FPU
        - [x] x87
        - [x] MMX
        - [x] SSE 
        - [x] lazy save and load
    - [x] HPET
        - [x] detect
        - [x] timer of 5000Hz
        - [ ] higher timing frequency stability
    - [x] CMOS time
    - [x] time syscall
- [x] USB
    - [x] UHCI
        - [x] framelist
        - [x] qh,td
        - [x] build list
        - [x] enumerating
        - [x] scsi ops
    - [x] EHCI
        - [x] almost copy from UHCI
- [ ] pipe
    - [x] anonymous pipe
    - [ ] named pipe
- [ ] signal
- [ ] ipc
- [x] build an install media
    - [x] insights into grub
    - [x] mkfs for ext2
    - [x] dd
    - [x] cp
    - [x] uuid
        - [x] read and write for user
    - [x] hex editor
- [ ] run on hardware
    - [ ] bug fix
        - [x] 1
        - [x] elf loader fix
        - [ ] real usb:failed

就是这样了，上面的内容应该会逐步完成(一边做一边写)  
***
### 后记
我并不是一个信科的学生(只是一个学物理的)，所以肯定会有不完善之处，欢迎指正。  
重新造轮子不是因为它能带给我们经济效益亦或是面试考试的价值，我做这件事只是为了更深入地学习。(我之前写的一个在接近尾声时因为奇奇怪怪的问题会有VFS死锁，而且效率极低)  
纸上得来终觉浅，绝知此事要躬行
***
## 远期的想法
asm编译器(还在等待中)  
C编译器(不知道要等待多久了)  
简易链接器(恐怕要爷关更了)
