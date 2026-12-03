# 锁清册（2026-11-21）

范围：以主仓库 `5ee01b6` 的清册为基础，后续新增锁按当前生产路径补充；以下源码路径均相对 `osx64/`。这是按锁名可检索的**生产路径局部图**，不是全系统无死锁证明。改动获取顺序、回调或中断路径时，应从调用点重审，不能把本表当作自动证明。

## 一、锁分类与实现

锁清册现在同时记录“对象职责”和“中断/抢占类别”。类别不是由调用者临时决定，而是锁实例的固定协议。

| 类别 | API | IF | `preempt_num` | `need_yield` | 适用对象 |
| --- | --- | --- | --- | --- | --- |
| IRQ-safe | `spin_lock` / `spin_unlock` | 获取时保存、释放时恢复 | 不增加 | 不检查 | hard IRQ、timer、scheduler handoff、allocator、console 以及任何 IRQ 可达数据 |
| preemption-only | `spin_lock_preempt` / `spin_unlock_preempt` | 保持原状 | 增加 | 最外层 unlock 消费 | 纯进程上下文，IRQ 不访问，且持锁期间不 schedule 的锁 |

`spin_lock` 在成功取得锁之后才写入 `saved_flags`，释放前读取，因此远端 spinning CPU 不会覆盖持锁 CPU 的 IF。它不依赖 `get_current()`，启动早期也可以使用。

`spin_lock_preempt` 不关本地 IF。timer IRQ 可以打断临界区，但 handler 只处理到期 timer/sleeper 并把需要调度的事实记录为 `CPU_ITEM.need_yield`，不在持锁期间 schedule。

允许中断锁的 unlock 顺序固定为：

```text
释放锁
intr = io_cli()
preempt_num--
if preempt_num == 0 && need_yield
    need_yield = 0
    schedule()
io_set_intr(intr)
```

先 `cli` 再清 `need_yield`，防止清标志后到 schedule 前又被 timer IRQ 置位，造成 double schedule。

IRQ-safe 锁不参与 `preempt_num`，也不检查 `need_yield`。它们自己保证持锁期间本 CPU 不进入 IRQ；因此不会在持锁期间产生新的 `need_yield`。

task switch 的汇编不再减少任何 preempt 计数。scheduler 必须在 `preempt_num == 0` 时进入 handoff；允许中断的锁不得跨 schedule 持有。

目前实际使用 preemption-only 的锁只有：

```text
task_manager.id_lock
cmos_lock
```

其余自旋锁仍是 IRQ-safe。ramfs/pipe 等自旋锁是否降级，必须先核对它们是否在持锁时嵌套 IRQ-safe 锁或进入 scheduler handoff；不能仅凭“IRQ 不访问”就迁移。`file_t.lock`、`inode_t.i_*`、VFS `mount/namespace`、ext2 位图/缓存锁、`scan_lock/unplug_lock`、`cache_gate` 是 mutex/rwlock 睡眠锁，不属于 preemption-only 自旋锁，也不允许在 IRQ 上下文获取。

### 当前迁移决定

| 锁组 | 类别 | 理由 | 后续 |
| --- | --- | --- | --- |
| `task_manager.id_lock` | preempt-only | 只在任务发布时短暂持有；IRQ 不访问；timer 可进入，`need_yield` 在最外层 unlock 消费 | 保持 |
| `cmos_lock` | preempt-only | RTC 寄存器串行化；调用者通常已关 IF；无 IRQ 访问 | 保持 |
| wait queue、`irq_event.wait`、`mutex_t.queue_lock`、`rwlock_t.lock` | IRQ-safe | IRQ/timer 唤醒与 scheduler handoff；栈上等待节点必须在切栈时原子交接 | 保持 |
| ready/timer/sleep、all-list、parent/childs、`pcb_t.timers` | IRQ-safe | timer、scheduler exit、信号唤醒直接可达 | 保持 |
| AHCI/UHCI/EHCI/xHCI/e1000e/keyboard、网络、PTY/UART/screen | IRQ-safe | 硬 IRQ 或异常输出路径；不能允许同核重入 | 保持 |
| `mm.lock`/slab/heap/page pool | IRQ-safe | timer 完成路径直接 `kfree`；按策略不延迟回收 | 保持 |
| `file_t.lock`、`inode_t.i_data_lock/i_meta_lock`、VFS mount/namespace、ext2 锁、`scan_lock/unplug_lock`、`cache_gate` | sleeping mutex/rwlock | 可睡眠、可在 VFS 回调中嵌套；不能作为自旋锁使用 | 保持 |
| ramfs/pipe/block-list 等剩余自旋锁 | IRQ-safe | 尚未证明不会嵌套 IRQ-safe 段或 handoff | 审计后决定是否降级 |


### 调度安全点

- timer IRQ 进入时读取 `current->preempt_num`。大于零时仍处理到期 timer 和 sleeper，但不 schedule；需要调度则置 `need_yield`。
- `irq_exit_resched()` 在 `preempt_num != 0` 时清 `resched_flags` 并置 `need_yield`，把实际调度推迟到最外层 preempt-only unlock。
- IRQ-safe 锁不需要在 unlock 时补查 `need_yield`；需要延迟的调度只会产生于允许中断的临界区，而该临界区的最外层 unlock 一定会检查。
- `mutex_t.queue_lock` 和 wait-queue 锁参与切栈 handoff，保持 IRQ-safe；`sleep_on_locked` / `sleep_on_interruptible_locked` 从队列锁保存的 IF 恢复中断状态。
- allocator 锁（`mm.lock`、slab/heap、page pool）按策略保持 IRQ-safe，timer 完成路径直接 `kfree`，不做延迟回收。
- `uart_tx_lock`、`screen_t.lock`、`system_screen.lock` 保持 IRQ-safe；IRQ/异常输出仍可能调用 `wb_printf` 或屏幕输出。

## 二、锁对象索引

表中的“位置”给出声明及主要使用文件；同型对象各有自己的锁实例。`read/write` 指读写锁模式，不代表另一把锁。

| 锁名（可 grep） | 位置、职责 | 主要获取点 | 分类 |
| --- | --- | --- | --- |
| `task_manager.id_lock` | `include/task.h`；分配任务 ID | `src/task/task.c:publish_task` | preempt-only |
| `task_manager.all_list.lock` | `include/task.h`；全任务链表，以及 `pcb_t.interrupt_wait_queue` 指针发布/撤销 | `src/task/task.c:publish_task/free_task/init_cwd_for_started_tasks`、`src/task/signal.c:sys_kill/signal_wake_sleepers`、`src/lib/waitqueue.c:sleep_on_interruptible_locked` | IRQ-safe |
| `task_manager.parent_lock` | `include/task.h`；父指针和子链表改挂/回收交接 | `src/task/task.c:publish_task/reparent_children/task_switch_complete_exit` | IRQ-safe（scheduler exit） |
| `pcb_t.children.lock` | `include/task.h`；每个父任务的子链表及 `exit_complete` 发布 | `src/task/task.c:sys_waitpid/reparent_children/task_switch_complete_exit` | IRQ-safe（scheduler exit） |
| `CPU_ITEM.ready_list.lock` | `include/machine/cpu.h`；每 CPU 就绪队列和切栈交接 | `src/task/task.c:schedule/__schedule_other_locked`、`src/machine/time.c:local_timer_timeout/tasks_travel` | IRQ-safe |
| `CPU_ITEM.timer_list.lock` | `include/machine/cpu.h`；每 CPU 定时器链表 | `src/machine/time.c:local_timer_timeout/tasks_travel`、`src/task/task.c:sys_exit`；`add_timer` 当前无生产调用 | IRQ-safe |
| `pcb_t.timers.lock` | `include/task.h`；任务级 timer 链表索引；当前实际由对应 CPU 的 `timer_list.lock` 保护 | 已初始化但当前无单独获取路径；任务 timer 的 add/cancel/迁移由 CPU timer 锁覆盖 | IRQ-safe（预留） |
| `wait_queue_t.lock` | `include/lib/wait_queue.h`；等待者入队/摘队，随所属对象存活；可中断等待在持锁时发布等待队列指针 | `src/lib/waitqueue.c:sleep_on_locked/sleep_on_interruptible_locked/wake_up_all`；实例见 PCB、pipe、PTY、AHCI 请求、定时睡眠对象 | IRQ-safe |
| `sleep_lock` | `src/machine/time.c`；全局 `sleepers` 定时睡眠链表，不保护单项的等待队列 | `sys_sleep_ms` 入链；BSP `timer_intr_soft` 摘到局部链后放锁，再唤醒 | IRQ-safe |
| `mutex_t.queue_lock` | `include/lib/safelist.h`；每把 mutex 的状态及栈上等待节点 | `src/lib/lock.c:mutex_lock/unlock`；外层使用者见 file、inode、ext2 | IRQ-safe（mutex 内部 spinlock） |
| `rwlock_t.lock` | `include/lib/safelist.h`；每把 rwlock 的读写状态及 FIFO 等待队列 | `src/lib/lock.c:read_lock/write_lock`；外层使用者见 VFS、inode、ext2 | IRQ-safe（rwlock 内部 spinlock） |
| `mm.lock` | `include/mm/page_pool.h`；物理页、slab/heap 和页表修改的全局串行化 | `src/mm/mm.c`、`src/mm/slab.c`；`kmalloc/kfree` 及合法懒页故障可间接取得 | IRQ-safe |
| `kbd_status->lock` | `include/machine/keyboard.h`；键盘状态与输入环 | `src/machine/keyboard.c:handle_scancode/keyboard_read` | IRQ-safe |
| `vfs_mgr.mount_lock` | `include/fs/fs.h`；挂载及设备注册的外层协议 | `src/fs/fs.c:sys_mount/umount/sync`、`src/fs/block.c`、`src/console/pty.c:pty_init` | sleeping rwlock |
| `vfs_mgr.namespace_lock` | `include/fs/fs.h`；路径、dentry 树和名称操作 | `src/fs/fs.c:vfs_lookup/open/dentry_cache_task` 及 VFS 系统调用；注册路径同上 | sleeping rwlock |
| `vfs_mgr.dentry_cache_list.lock` | `include/fs/fs.h`；零引用 dentry 的缓存队列 | `src/fs/fs.c:dentry_get/dentry_put/dentry_cache_task` | IRQ-safe |
| `block_mgr.block_list.lock`、`block_mgr.device_list.lock`、`real_device_t.children.lock` | `src/fs/block.c`、`include/fs/block.h`；通过 `spin_list_add_tail/del_init` 保护设备、磁盘和分区链表的单次改动 | `block_register/block_unregister`；`read_partitions/mount_root/mbr_scan/sys_reload_partition` 的遍历另依赖下述调用阶段或 VFS 写锁 | IRQ-safe |
| `block_device_t.cache_gate` | `include/fs/block.h`；同盘写入取读侧，flush 取写侧，阻止刷新越过已进入块层的写入 | `src/fs/block.c:partition_write/block_flush_disk`；调用驱动前取得，驱动返回后释放 | sleeping rwlock |
| `file_t.lock` | `include/fs/fs.h`；共享 file 的位置与单次 I/O | `src/fs/fs.c:vfs_read/vfs_write`；`sys_getdent/lseek` | sleeping mutex |
| `inode_t.i_data_lock` | `include/fs/fs.h`；同一 inode 的写入、截断串行化 | `src/fs/fs.c:vfs_write/vfs_open(O_TRUNC)/sys_ftruncate/sys_truncate` | sleeping mutex |
| `inode_t.i_meta_lock` | `include/fs/fs.h`；大小、映射及目录元数据的读写交接，也排斥截断与普通写 | `src/fs/fs.c:vfs_read/write/lookup/getdent/sys_ftruncate/sys_truncate`；`src/fs/ext2.c` 的目录项、unlink 和改名 helper | sleeping rwlock |
| `cache_lock`、`flush_lock` | `src/fs/file_cache.c`；分别保护文件页索引、pin/dirty/冻结状态，以及串行化全局写回与离线回收遍历 | `get_page/file_cache_page_*`、`flush_pages/file_cache_discard_offline_disk` | IRQ-safe spinlock、sleeping mutex |
| `mapping_lock` | `src/mm/mmap.c`；共享映射登记和 PTE 撤销、文件页冻结期间固定映射集合；将共享页写缺页的 EOF 检查与 PTE.W 授权和截断串行化 | `sys_mmap/munmap`、`fork/exit/exec`、`vm_shared_fault`、`vm_shared_snapshot_batch/vm_shared_set_size`；末次 inode 释放前先放锁 | sleeping mutex |
| `transaction_lock` | `src/mm/tlb_transaction.c`；一次全 CPU TLB 代数事务及其失效地址数组 | 文件页快照和截断；各 CPU 的 `tlb_safe_point` 不取锁，只确认代数 | sleeping mutex |
| `ext2_inode_cache_lock` | `src/fs/ext2.c`；全局 inode 缓存查找、发布和摘除 | `ext2_inode_cached_get/ext2_inode_cache_publish/ext2_inode_cache_remove` | sleeping mutex |
| `ext2_fs_info_t.sync_gate` | `include/fs/ext2.h`；普通分配/释放用读侧，元数据同步用写侧 | `src/fs/ext2.c:ext2_alloc/free_block/inode/ext2_sync_fs` | sleeping rwlock |
| `ext2_group_desc_cache_t.block_lock`、`inode_lock` | `include/fs/ext2.h`；每组位图与组内空闲计数 | `src/fs/ext2.c:ext2_alloc/free_block/inode` | sleeping mutex |
| `ext2_group_desc_cache_t.inode_table_lock` | `include/fs/ext2.h`；每组 inode 表块的读改写 | `src/fs/ext2.c:ext2_read/write_inode` | sleeping mutex |
| `ext2_fs_info_t.free_count_lock` | `include/fs/ext2.h`；跨组超级块空闲计数 | `src/fs/ext2.c:ext2_alloc/free_block/inode` | sleeping mutex |
| `ramfs_sb_info_t.lock`、`ramfs_node_t.lock` | `include/fs/ramfs.h`；节点索引/号分配，以及目录项；普通文件数据与大小由 VFS `inode_t.i_meta_lock` 保护 | `src/fs/ramfs.c:ramfs_find/alloc/discard_node`、`ramfs_lookup/create/mkdir/unlink/rmdir/rename/readdir` | IRQ-safe |
| `pipe_t.lock`、`pipe_t.read_wq.lock`、`pipe_t.write_wq.lock` | `include/fs/pipe.h`；环形缓冲区、端点状态及阻塞交接 | `src/fs/pipe.c:pipe_read/write/release` | IRQ-safe |
| `pty_pair_t.lock`、`line_discipline.lock`、`wq_s_r.lock`、`wq_s_w.lock` | `include/fs/pty.h`；两个方向的缓冲区、规范行编辑及阻塞交接 | `src/console/pty.c:ldisc_input/pty_*_read/write/release` | IRQ-safe |
| `pty_slots_lock` | `src/console/pty.c`；动态 PTY 槽中缓存的 pair 指针只发布一次，pair 内容仍由自身锁保护 | `pty_pair_get`；分配与初始化在取槽锁之前完成，失去发布竞赛时放锁后释放新 pair | IRQ-safe |
| `ahci_device_t.lock`、`ahci_request_t.wq.lock` | `include/machine/disk/ahci.h`；请求队列、活动槽、完成状态及提交者睡眠 | `src/machine/ahci.c:ahci_submit/ahci_kernel_thread/ahci_finish_request` | IRQ-safe |
| `scan_lock`、`unplug_lock` | `src/machine/usb_scan.c`；分别串行化用户发起的扫描代际与安全离线代际 | `sys_usb_scan/usb_unplug_request`；请求者等拓扑线程确认时持相应 mutex，不持控制器、VFS 或块设备锁 | sleeping mutex |
| `xhci_controller_state_t.io_lock` | `src/machine/xhci.c`；同一控制器的 Slot、命令环、事件环与拓扑代际 | BOT I/O、Hub/端口枚举与 detach；块设备离线和发布在此锁外完成 | IRQ-safe |
| `ehci_controller.periodic_lock/tt_lock/qh_reclaim_lock`、`ehci_device.bot_lock`、`ehci_periodic_qh.request_lock` | `include/machine/usb/ehci.h`；分别串行化周期表、TT split/清错、异步 QH 回收、每接口 BOT 命令与周期请求 | `src/machine/ehci.c` 的传输、Hub、BOT 恢复及 QH 撤销；已核对的嵌套边见下表 | IRQ-safe |
| `uhci_device_t.lock/bot_lock`、请求 `wq.lock` | `include/machine/usb/uhci.h`；队列/活动请求、接口 BOT 命令与完成等待 | `src/machine/uhci.c` 的提交、工作线程、BOT 恢复与同步请求 | IRQ-safe |
| `state_lock` | `src/net/net.c`；IPv4 配置及代际、ARP、Redirect、地址探测、ICMP Echo 和 IP 标识/错误限速状态 | `config_snapshot/net_set_config/resolve_mac/receive_arp/receive_icmp`；网络线程和用户调用均会取得 | IRQ-safe |
| `udp_lock` | `src/net/net.c`；UDP 端口槽、接收队列、发送匹配记录、ICMP 错误与路径 MTU 缓存 | `net_udp_open_ex/udp_release/receive_udp/net_udp_recvfrom/receive_icmp_error` | IRQ-safe |
| `tcp_lock` | `src/net/net.c`；TCP 活跃槽、监听待接槽、收发状态和 TIME-WAIT/FIN-WAIT-2 紧凑记录 | `receive_tcp/net_tcp_connect/listen/accept/send/recv/tcp_drain_accepted/tcp_release` | IRQ-safe |
| `control_lock` | `src/net/net.c`；有界控制帧环的头、数量与入队副本 | `send_control_frame/drain_control_frames`；网络线程是唯一出队者 | IRQ-safe |
| `e1000e_device_t.tx_lock` | `src/machine/e1000e.c`；TX 描述符下标、DMA 页内容及 TDT 发布 | `e1000e_send` 只用 `spin_trylock`；RX 仅网络线程轮询，硬 IRQ 不操作 RX 描述符 | IRQ-safe |
| `irq_event_t.wait.lock` | `include/lib/irq_event.h`；网络、TCP、UDP 三个常驻事件各有一条等待队列 | `src/lib/irq_event.c:irq_event_wait/signal/signal_irq/dispatch`；sequence/pending_irq 为原子字段 | IRQ-safe |
| `uart_tx_lock` | `src/machine/uart.c`；一次普通 `uart_write` 的整段发送，BSP 在 `uart_init` 初始化 | `src/lib/printf.c:wb_printf/color_printf`、`src/console/kconsole.c:display_server`；致命异常用 `uart_write_emergency` 无锁输出 | IRQ-safe |
| `cmos_lock` | `src/machine/cmos.c`；串行化 RTC 寄存器读写和更新位检查，调用前关闭本地 IF | `cmos_read_epoch_seconds/cmos_write_epoch_seconds`；后者可由 `/sys/time/rtc_sync` 写回调进入 | preempt-only |
| `screen_t.lock`、`system_screen.lock` | `include/view/view.h`；各 TTY 内存画面及实际显存 | `src/view/view.c:screen_print/screen_switch` | IRQ-safe |

已声明但当前无有效获取路径：`super_block_t.sb_lock`（sleeping rwlock）、`vfs_mgr.mount_list.lock`、`vfs_mgr.inode_list.lock`（spin_list spinlock）、`pcb_t.timers.lock`（预留 spinlock，见 `include/fs/fs.h`、`include/task.h`）；其中挂载链表依赖 `vfs_mgr.mount_lock`，任务定时器链表依赖对应 CPU 的 `timer_list.lock`，不要把“已初始化”理解成“该成员锁正在保护链表”。`ap_startup_lock` 是 `src/boot.asm` 的启动期原子交接，不走 `spin_lock`。EHCI/UHCI/xHCI 的完整跨回调锁序还需单独审查，不能由上面几行推断已经覆盖全部 USB 入口。

## 三、锁关系与调用协议

`A -> B` 表示**持有 A 时取得 B**；同一行里的链条只表达相邻已确认边，不表示每个入口都同时持有整条链。`#PF -> mm.lock` 是持锁访问合法懒用户页时的间接边。释放 A 后才取得 B 的顺序不记作锁边。

| 已确认关系 | 生产入口 / 约束 |
| --- | --- |
| `task_manager.id_lock -> task_manager.all_list.lock` | `publish_task`；其它 all-list 遍历不反取 ID 锁。 |
| `task_manager.parent_lock -> pcb_t.children.lock` | 发布、改挂、退出完成；改挂两个 child 锁时先退出任务后 init。 |
| `pcb_t.children.lock -> wait_queue_t.lock` | `sys_waitpid` 的检查与入队交接；进入睡眠前已释放 child 锁。 |
| `wait_queue_t.lock -> task_manager.all_list.lock` | `sleep_on_interruptible_locked` 先检查待处理信号，再发布 `interrupt_wait_queue`；醒来后已不持队列锁，另取 all-list 锁清指针。时钟扫描的反向取得只使用 `spin_trylock`，不能改成阻塞获取。 |
| `wait_queue_t.lock -> CPU_ITEM.ready_list.lock`；`mutex_t.queue_lock -> CPU_ITEM.ready_list.lock` | `sleep_on_locked` / `mutex_lock` 切栈；普通唤醒在队列锁内摘节点并先标记 `TASK_STATE_READY`，放队列锁后才取 ready 锁发布，故普通唤醒路径不是反向持锁边。信号 IRQ 仅以 trylock 在仍持队列锁时直接入 ready。 |
| `task_manager.all_list.lock -> wait_queue_t.lock(try) -> CPU_ITEM.ready_list.lock(try)` | 时钟中断 `signal_wake_sleepers` 扫描可中断等待；任何一次 trylock 失败均放弃该项并请求下个 tick 重试。持这些锁时只摘等待节点、改状态和入 ready，不访问用户页、不释放等待队列。`sys_kill` 在 all-list 锁内只置原子 pending 位和唤醒请求。 |
| `wait_queue_t.lock -> sleep_lock` | `sys_sleep_ms` 在持有新定时项的等待队列锁时把它加入 `sleepers`；到期路径先在 `sleep_lock` 下摘项，放锁后才取该等待队列锁唤醒。 |
| `CPU_ITEM.ready_list.lock -> CPU_ITEM.timer_list.lock` | `local_timer_timeout`、`tasks_travel`；跨 CPU 迁移按 `CPU_ITEM *` 地址次序获取两组锁。`sys_exit` 单取 timer 锁摘节点，解锁后释放。 |
| `vfs_mgr.mount_lock -> vfs_mgr.namespace_lock` | 挂载、卸载、同步及设备注册/注销；普通路径查找只取 namespace。 |
| `vfs_mgr.mount_lock -> vfs_mgr.namespace_lock -> block_mgr.block_list.lock/device_list.lock/real_device_t.children.lock` | `block_register` 先发布 devfs 和 sysfs 节点，再经 `spin_list_add_tail` 分别加入块设备、磁盘或父磁盘分区链；`block_unregister` 当前只在分区重扫或手动 unplug 的 VFS 写锁内进入，两个链锁分次获取而非嵌套。当前无链锁反取 VFS 锁的生产路径。 |
| `vfs_mgr.mount_lock -> vfs_mgr.namespace_lock -> inode_t.i_meta_lock(sysfs 目录)` | `sysfs_populate_boot_info/sysfs_pci_register/block_register/block_unregister/block_disk_unpublish` 发布或摘除只读属性；`dentry_set_parent` 短暂取得父目录 meta 写侧。`sysfs_read` 在普通 `file_t.lock -> inode_t.i_meta_lock` 下只复制已缓存文本或读取块状态原子值，不再取得 VFS、驱动或 PCI 配置空间锁。 |
| `file_t.lock -> inode_t.i_meta_lock -> cmos_lock` | `/sys/time/rtc_sync` 是 `/sys` 的写入例外：`vfs_write` 进入回调后调用 `cmos_write_epoch_seconds`，该函数先关本地 IF 再取 `cmos_lock`；它不反取 VFS 锁。普通 `/sys` 属性仍只读。 |
| `vfs_mgr.namespace_lock -> inode_t.i_meta_lock`；`vfs_mgr.namespace_lock -> vfs_mgr.dentry_cache_list.lock` | 路径/名称操作、`getdent` 和缓存淘汰；淘汰先放 cache 锁才取父 inode 锁。 |
| `inode_t.i_meta_lock -> vfs_mgr.dentry_cache_list.lock` | 持目录 inode 锁的 `dentry_get/put`；当前未见持 cache 锁反取 inode 锁。 |
| `vfs_mgr.namespace_lock -> file_t.lock -> inode_t.i_meta_lock` | `sys_getdent`；回调写内核暂存记录，解锁后复制给用户。 |
| `file_t.lock -> inode_t.i_data_lock -> inode_t.i_meta_lock` | 普通写入；读是 `file_t.lock -> inode_t.i_meta_lock`。pipe/设备写只取 meta 读侧，以允许对端推进。 |
| `flush_lock -> inode_t.i_data_lock -> inode_t.i_meta_lock -> mapping_lock -> transaction_lock` | 文件页写回以 16 页为批量冻结。IPI 确认和内核写凭证结束前会等待；不持全局 `mount_lock/namespace_lock`。`copy_to_user` 短暂持 `mapping_lock -> cache_lock` 检查 EOF 并领取凭证，实际拷贝和归还凭证在锁外；无睡眠信号路径只尝试取锁。共享页写缺页亦短暂持 `mapping_lock -> cache_lock`，冻结时放锁等待。IPI 确认不反取 `mapping_lock`。 |
| `inode_t.i_data_lock -> inode_t.i_meta_lock -> mapping_lock` | 截断冻结共享页并确认 TLB 后更新 size；`sys_truncate` 已先固定 inode 与挂载并释放 `mount_lock`，`O_TRUNC` 在 open 放掉 mount 锁后执行。 |
| `inode_t.i_meta_lock -> ext2_fs_info_t.sync_gate`；`ext2_fs_info_t.sync_gate -> ext2_group_desc_cache_t.block_lock/inode_lock -> ext2_fs_info_t.free_count_lock` | ext2 写入/目录项修改触发分配或释放；同步持 `mount -> namespace -> sync_gate` 写侧，当前不反取 inode 锁。 |
| `inode_t.i_meta_lock -> ext2_group_desc_cache_t.inode_table_lock` | ext2 inode 写盘；`ext2_inode_cache_lock` 与表块锁的已核对路径不同时持有。 |
| `inode_t.i_meta_lock(目标) -> inode_t.i_meta_lock(父目录)` | 仅 `ext2_unlink` 写目标 inode 失败后的补名路径；适用范围与禁止的反向路径见下述协议。 |
| `ramfs_node_t.lock(低地址) -> ramfs_node_t.lock(高地址)`；`ramfs_node_t.lock -> ramfs_sb_info_t.lock` | `ramfs_rename` 跨目录按地址排序；`ramfs_lookup` 持目录节点锁查全局节点索引。`unlink/rmdir` 现在只在目录锁内摘项，锁外释放内存。 |
| `pipe_t.lock -> pipe_t.read_wq.lock/write_wq.lock`；`line_discipline.lock -> pty_pair_t.lock/wq_s_r.lock`；`pty_pair_t.lock -> wq_s_r.lock/wq_s_w.lock` | `pipe_read/write/release`、PTY 行输入/读写/关闭；睡眠时先放缓冲区锁，队列锁再交给调度器。唤醒队列锁释放后才发布 ready。 |
| `line_discipline.lock` 放锁后 `task_manager.all_list.lock` | `ldisc_input` 在行锁内处理 VINTR、读取原子的 `foreground_pgid`，放锁后才调用 `sys_kill`；因此 Ctrl+C 路径不形成 `line_discipline.lock -> all_list.lock` 的嵌套边。 |
| `ahci_device_t.lock -> ahci_request_t.wq.lock`；`ahci_device_t.lock -> CPU_ITEM.ready_list.lock` | 提交和完成；`wake_up_all` 在设备锁内放请求队列锁后逐个发布 ready。`ahci_send` 持设备锁翻译懒页时还有条件边 `-> mm.lock`。 |
| `file_t.lock/inode_t.i_meta_lock -> block_device_t.cache_gate(read) -> 驱动`；`block_device_t.cache_gate(write) -> 驱动` | `partition_write` 取读侧直到本次写回调返回，`block_flush_disk` 取写侧直到 flush 回调返回；此锁不代替设备下线状态与 `in_flight_io` 计数。驱动回调可再取 AHCI 或 USB 自身锁，改动时须沿具体回调展开。 |
| `block_device_t.flush_lock -> cache_entry_t.io_lock -> block_device_t.cache_gate(read) -> 驱动`；`cache_entry_t.io_lock -> cache.lock` | AHCI、USB 共用的脏块提交与相邻块合并；`cache.lock` 不跨设备 I/O。手动 USB 拔出先关 `BLOCK_ONLINE` 准入并等 `in_flight_io` 清零，再按此顺序写回，最后发设备 flush。写回失败则不关闭 USB Slot；物理断开后无法写回的脏块在设备 OFFLINE 后从缓存摘除并报告数量。 |
| `vfs_mgr.mount_lock(read) -> flush_lock -> inode_t.i_data_lock -> inode_t.i_meta_lock -> cache_lock` | USB 物理离线后，撤销设备节点前遍历文件页缓存；挂载锁保护超级块寿命，写回锁排斥并发遍历。只丢弃未固定的页；孤儿 inode 的最后引用在 inode 锁释放后才归还。正常在线写回失败仍保留脏页等待重试。 |
| `scan_lock` / `unplug_lock` 等待拓扑线程 | sleeping mutex |
| `ehci_device.bot_lock -> ehci_controller.tt_lock`；`ehci_periodic_qh.request_lock -> ehci_controller.periodic_lock` | BOT 错误恢复持接口命令锁再串行化 TT；周期 QH 的提交/撤销先取本 QH 请求锁，再切换或重建周期表。其余 EHCI/QH、UHCI 与 xHCI 回调仍须做完整锁序核对。 |
| `xhci_controller_state_t.io_lock` 与块设备离线/发布分阶段 | xHCI 在 `io_lock` 下操作命令和拓扑代际；`block_disk_prepare_unplug`、设备注册与摘除由调用者在锁外执行，避免设备层的 `mount_lock -> namespace_lock` 反向依赖。 |
| `state_lock`、`udp_lock`、`tcp_lock`、`control_lock` 分次取得 | 已核对的网络入口先在 `state_lock` 下取得配置/代际快照，放锁后才操作 UDP/TCP 槽；ICMP 错误按协议分别取得 UDP 或 TCP 锁，配置变化先放 `state_lock` 再取 `udp_lock` 清旧队列。控制帧先在 TCP/UDP 锁内构造到局部缓冲，放锁后才取 `control_lock` 入队。当前不依靠这四把锁之间的嵌套顺序。 |
| `control_lock`、`state_lock`、`e1000e_device_t.tx_lock(try)` 分阶段取得 | 网络线程复制控制队列头后放 `control_lock`，再检查代际、重查路由并发送；数据发送也在协议锁外调用 NIC。`e1000e_send` 拷贝到专用 DMA 页并发布 TDT，忙时立即失败；调用者决定短时重试或保留控制帧。这些步骤没有同时持有上述锁。 |
| `irq_event_t.wait.lock -> CPU_ITEM.ready_list.lock` | 等待者在关 IF 下持事件队列锁入队，并由调度器接力取得 ready 锁；事件唤醒先放队列锁再发布 ready。NIC 硬 IRQ 确认中断后更新事件序号并直接唤醒事件等待者；`irq_event_signal_irq` 不再因 `preempt_num` 延迟。网络线程处理 RX 并在释放 TCP/UDP 锁后通知各自事件。硬 IRQ 不取得 `state_lock/udp_lock/tcp_lock/control_lock`。 |
| `调用者已有锁 -> uart_tx_lock` | 普通 UART 写入只轮询/写 COM1，不再取得其它软件锁；`wb_printf/color_printf` 在写 UART 返回后才进入 PTY/屏幕。`src/protect.c` 的致命异常绕过该锁，输出可与普通写交错。 |
| `pty_slots_lock` 无向外软件锁边 | `pty_pair_get` 在取锁前分配并初始化新 pair，短暂持锁仅发布指针；失败候选在放锁后释放。pair 的数据锁与槽锁不同时持有。 |
| `screen_t.lock -> system_screen.lock` | `screen_print/screen_switch`；显示线程的键盘读取、PTY I/O 在绘制前返回，未持其内部锁。 |
| `file_t.lock/inode_t.i_meta_lock -> #PF -> mm.lock` | 普通用户 I/O 的合法懒页；这是预期缺页，当前 `mm.lock` 持有区未发现反取 VFS 锁。内存耗尽时分配器可能持 `mm.lock` 停本核，是单独的活性缺陷。 |

### `ext2_unlink` 的子 meta → 父 meta 协议

这里的“子”是待删除的**非目录**目标 inode，“父”是其所在目录 inode；两者不是同一对象。这条锁边只允许在 `sys_unlink` 持 `vfs_mgr.namespace_lock` **写侧**调用 `ext2_unlink` 时使用。

1. 正常顺序：`ext2_dir_remove_entry` 独自取放父 `i_meta_lock`；成功后，`ext2_unlink` 才取得子 `i_meta_lock`，更新链接数并写目标 inode。正常成功路径不同时持有两把 meta 锁。
2. 单次目标写盘失败：为了在向 VFS 报错前恢复磁盘名字，`ext2_unlink` 保持子 `i_meta_lock`，通过 `ext2_dir_add_entry` 暂时取得父 `i_meta_lock`。该 helper 返回时必须已释放父锁；调用者随后释放子锁，再返回或完成删除。故实际嵌套是 `namespace(write) -> child.i_meta(write) -> parent.i_meta(write)`。
3. 禁止反向嵌套：任何持父 `i_meta_lock` 的路径，都不得在未释放它时取得该子 `i_meta_lock`。当前名称操作、目录查找和缓存淘汰受 namespace 锁排斥；可并发的已打开文件写入只持子 meta，不取父 meta。因此当前没有与这条边构成环的生产路径。
4. 增加绕开 namespace 锁的目录入口、在父 meta 锁内调用子 inode 回调，或改动回滚顺序时，必须先重新检查这条边及所有反向边。持续写错时的磁盘一致性属于独立 fsck 专题，不由此锁协议保证。

### VFS 回调入口的锁前提

表中只写回调进入时已持有的锁；回调自身的设备、ext2 或 ramfs 锁仍须按上一表逐边展开。名称操作的 namespace 锁使目录项和 ramfs 裸节点在回调期间保持可查；文件操作靠打开 file 持有 inode/dentry/挂载引用。

| 入口与回调 | 回调进入时已持有 | 回调返回后的交接 |
| --- | --- | --- |
| `vfs_lookup_result_locked -> inode_ops->lookup` | 调用者的 `namespace_lock` 读或写侧；查找者的当前 dentry 引用 | 在父 inode meta 写侧二次检查并插入缓存 dentry；临时 inode/dentry 的失败释放在 namespace 锁内完成。 |
| `vfs_open -> inode_ops->create`、`sys_mkdir -> mkdir` | `namespace_lock` 写侧；`sys_open` 还持 `mount_lock` 读侧 | 底层成功后才把新 dentry 接入父链；`vfs_open` 在释放 namespace 锁后、持有查找引用期间调用 `file_ops->open`。 |
| `sys_unlink -> unlink`、`sys_rmdir -> rmdir`、`sys_rename -> rename` | `namespace_lock` 写侧；目标及相关父目录均有临时 dentry 引用 | 回调成功后在父 inode meta 锁下移动/摘除 VFS 链。`rename` 覆盖已有目标时先在此锁下删除目标，再移动源；两个底层操作不是原子替换，第二步失败可使目标名称消失，断电也有同样缺口。ext2 持续 I/O 错误的回滚仍单独开放。 |
| `vfs_read -> file_ops->read` | `file_t.lock -> inode_t.i_meta_lock` 读侧 | 回调更新共享 file 位置；用户页合法缺页可在这两把可睡眠锁下发生。 |
| `vfs_write -> file_ops->write` | `file_t.lock -> inode_t.i_data_lock -> inode_t.i_meta_lock`；普通文件取 meta 写侧，其余取读侧 | 普通文件的 size/数据/截断互斥；设备和 pipe 的对端可在 meta 读侧继续推进。 |
| `sys_getdent -> file_ops->readdir` | `namespace_lock` 读侧、`file_t.lock`、`inode_t.i_meta_lock` 读侧 | 回调填内核暂存记录；这些锁全部释放后才写用户页。 |
| `vfs_open(O_TRUNC)/sys_ftruncate/sys_truncate -> inode_ops->setattr` | `inode_t.i_data_lock -> inode_t.i_meta_lock -> mapping_lock`；路径截断在等待前释放 `mount_lock` | 截断先冻结共享映射；文件 inode 由 FD 或显式 inode/mount 引用保活。 |
| `sys_sync/sys_umount -> super_ops->sync_fs` | `mount_lock -> namespace_lock` 写侧；ext2 回调再取 `sync_gate` 写侧 | 同步完成或报错后才能卸载；回调不反取 VFS file/inode/namespace 锁。 |
| `vfs_close/inode_put -> release/delete` | 无统一外层 VFS 锁；最后引用持有对象至回调返回 | release 先于 inode/dentry/sb put；ext2 delete 先摘 inode 缓存，再回收磁盘块。 |

### 中断与等待的共同约束

- `spin_lock` 是 IRQ-safe 锁：保存调用者 IF、关本地中断、取得锁，释放时恢复 IF；它**不增加** `preempt_num`。`spin_lock_preempt` 才增加 `preempt_num`，允许 timer IRQ 进入但禁止 schedule。`timer_intr_soft` 在 `preempt_num > 0` 时处理到期 timer/sleeper，置 `need_yield`，不取调度锁。键盘 IRQ1 的任务侧 `keyboard_read` 在取 `kbd_status->lock` 前关本地 IF。当前启用的 IRQ1/IRQ2 是 interrupt gate；新增 IRQ 必须逐把锁重新核对同核重入。
- `sig_pending`、`sig_blocked`、`signal_wake_requested` 和 PTY `foreground_pgid` 使用原子访问，不是另设的自旋锁。handler 深度、可信现场及 restorer 由当前任务在返回用户态路径修改；其他 CPU 仅通过原子 pending/blocked 位和上面的锁协议与它交接。时钟中断唤醒不直接投递用户 handler 或调用 `sys_exit`，这些动作只在返回用户态的边界进行。
- `src/net/ipv4_frag.c` 的重组槽没有单独的锁：`ipv4_frag_push/release/expire/clear` 当前只由 `net_poll_thread` 的 RX/维护路径调用，硬 IRQ 不调用 `net_receive`。若以后并行收包或由其它线程清槽，必须先增加串行化，并保证完成帧在 `ipv4_frag_release` 前不被复用。
- 调度和等待路径在关 IF 后进入；`task_switch_unlock` / `task_switch_double_unlock` 切到新栈后才释放 ready 锁（双锁版再释放等待队列锁），且**不再修改 preempt 计数**。可中断等待仍使用当前 PCB 内的等待节点；提前唤醒先摘节点，任务从调度返回后才清 `interrupt_wait_queue`。`rwlock_t.lock` 的 FIFO 交接只约束排队顺序，不保证持锁 I/O 的完成上界。
- 对象保活是锁序成立的前提：file/inode/挂载的引用、AHCI 提交者同步等待、当前一个 PCB 只执行一个系统调用。旧版详细所有权表随归档清理，后续应按当前代码重审。普通 I/O 锁内合法缺页是已记录的锁边；物理页耗尽、AHCI 命令引擎永久不停和实机 USB DMA 分别留在后续专题。不能从本表推断全系统已无死锁。
- `read_partitions`/`mount_root` 的启动遍历依赖枚举阶段顺序，不持块链表自旋锁。运行期 `usb scan` 已能由各控制器拓扑线程注册磁盘；运行期分区重扫和 USB 离线依赖 mount/namespace 写锁及块设备状态/引用交接。新增异步枚举路径时必须核对这些保护是否覆盖每个裸遍历，不能沿用“仅初扫注册”的旧推理。
