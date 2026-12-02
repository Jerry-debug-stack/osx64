#include "task.h"
#include "const.h"
#include "exec_args.h"
#include "uconst.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "mm/tlb_transaction.h"
#include "lib/string.h"
#include "machine/cpu.h"
#include "machine/msr.h"
#include "machine/apic.h"
#include "lib/io.h"
#include "lib/timer.h"
#include "fs/fs.h"
#include "fs/pty.h"
#include "fs/fcntl.h"
#include "user_layout.h"
#include "view/view.h"

extern GLOBAL_CPU *cpus;
extern int fd_close(pcb_t *proc, int fd);

#define RESCHED_WAKE_IDLE 1U
#define RESCHED_WAKE_IO 2U

extern void asm_task_start_go_out(void);
extern void task_switch_unlock(pcb_t *old,pcb_t *new,spinlock_t *lock,
                               uint32_t *preempt_num, bool finishing_exit);
extern void task_switch_double_unlock(pcb_t *old,pcb_t *new,spinlock_t *lock, uint32_t *preempt_num,spinlock_t *wq_lock);
extern _Noreturn void asm_task_start(uint64_t rsp);
extern void asm_fork_child_back(void);

extern void init(void);
extern void idle(void);

task_manager_t task_manager;
pcb_t *pcb_of_init;

static void publish_task(pcb_t *new_task);
static void add_to_cpu_n_ready_list(pcb_t *task,uint32_t n);
static void free_task(pcb_t *task);
static void reparent_children(pcb_t *task);
static pcb_t *put_thread(char *name, void *addr, pcb_t *parent,bool is_ker,void *arg);
static pcb_t *kernel_thread(char *name, void *addr,pcb_t *parent,uint32_t n,void *arg);

void init_task(void)
{
    /* task manager */
    spin_list_init(&task_manager.all_list);
    task_manager.next_free_id = 0;
    spin_lock_init(&task_manager.id_lock);
    spin_lock_init(&task_manager.parent_lock);
    /* 各个cpu的idle进程 */
    CPU_ITEM* item;
    for(uint32_t i = 0;i < cpus->total_num;i++){
        item = &cpus->items[i];
        spin_list_init(&item->ready_list);
        item->total_ready_num = 0;
        pcb_t *pcb_of_idle = put_thread("idle",idle,NULL,true,NULL);
        if (!pcb_of_idle)
            halt();
        pcb_of_idle->cpuid = i;
        publish_task(pcb_of_idle);
        item->idle = pcb_of_idle;
        item->now_running = pcb_of_idle;
        __atomic_store_n(&item->idle_hint, 1, __ATOMIC_RELEASE);
        __atomic_store_n(&item->resched_flags, 0, __ATOMIC_RELAXED);
        item->io_preempt_used = 0;
    }
    /* 初始化init进程 */
    pcb_of_init = kernel_thread("init",init,NULL,-1,NULL);
}

static pcb_t *kernel_thread(char *name, void *addr,pcb_t *parent,uint32_t n,void *arg){
    uint32_t target;
    if (n == (uint32_t)-1){
        target = get_logic_cpu_id();
    }else{
        target = n;
    }
    uint8_t intr = io_cli();
    pcb_t *ret = put_thread(name,addr,parent,true,arg);
    /* These callers have no recovery path if a kernel service is missing. */
    if (!ret)
        halt();
    ret->cpuid = target;
    publish_task(ret);
    add_to_cpu_n_ready_list(ret,target);
    io_set_intr(intr);
    return ret;
}

extern uint64_t *vir_ptable4;

/**
 * @note 事实上,在put时只有填入parent=nowrunning(当前进程),
 * 才是合法的,否则存在内存不安全问题,
 * parent不是自己,则可能随时退出,进而可能访问无效内存(new_task->parent)
 * parent选项的存在是为了可能的疑难问题
 */
static pcb_t *put_thread(char *name, void *addr, pcb_t *parent,bool is_ker,void *arg)
{
    pcb_t *new_task = kmalloc(DEFAULT_PCB_SIZE);
    if (!new_task)
        return NULL;
    INIT_LIST_HEAD(&new_task->all_list);
    INIT_LIST_HEAD(&new_task->child_list_item);
    INIT_LIST_HEAD(&new_task->other_list_item);
    INIT_LIST_HEAD(&new_task->ready_list_item);
    INIT_LIST_HEAD(&new_task->wait_list_item);
    wait_queue_init(&new_task->wait_queue);
    spin_list_init(&new_task->timers);
    posix_timers_init(new_task);
    new_task->cr3 = (uint64_t)vir_ptable4;
    new_task->user_brk = USER_HEAP_START;
    new_task->vm_regions = NULL;
    new_task->cpuid = 0;
    new_task->preempt_num = 0;
    new_task->io_wakeup_sampled = 0;
    new_task->io_wakeup_stamp = 0;
    new_task->cpu_hpet_ticks = 0;
    new_task->child_cpu_hpet_ticks = 0;
    new_task->child_sys_hpet_ticks = 0;
    new_task->run_start_hpet = 0;
    new_task->sys_hpet_ticks = 0;
    new_task->syscall_run_start_hpet = 0;
    new_task->in_syscall = false;
    new_task->tty_restore_pair = NULL;
    new_task->tty_restore_version = 0;
    new_task->last_connect_error_valid = 0;
    new_task->fpu.used_fpu = false;
    new_task->fpu.fpu_dirty = false;
    /* childs */
    spin_list_init(&new_task->childs);
    /* name */
    if (name)
    {
        uint32_t length = strlen((const char*)name);
        new_task->name = kmalloc(length + 1);
        if (!new_task->name) {
            kfree(new_task);
            return NULL;
        }
        strcpy(new_task->name, name);
    }
    else
    {
        new_task->name = NULL;
    }
    /* Take the parent's cwd reference only after all allocations succeed. */
    if (parent)
    {
        new_task->cwd = parent->cwd;
        if (new_task->cwd)
            getin_cwd(new_task->cwd);
        new_task->root = parent->root;
        if (new_task->root)
            getin_cwd(new_task->root);
        new_task->user_gs_base = parent->user_gs_base;
        new_task->user_fs_base = parent->user_fs_base;
        new_task->parent = parent;
    }
    else
    {
        new_task->cwd = NULL;
        new_task->root = NULL;
        new_task->user_gs_base = 0;
        new_task->user_fs_base = 0;
        new_task->parent = NULL;
    }
    memset(new_task->fds, 0, sizeof(new_task->fds));
    new_task->is_ker = is_ker;
    new_task->magic = TASK_MAGIC;
    new_task->signal = 0;
    new_task->terminate_requested = false;
    new_task->sig_pending = 0;
    new_task->sig_blocked = 0;
    memset(new_task->sig_handlers, 0, sizeof(new_task->sig_handlers));
    new_task->sig_restorer = 0;
    new_task->pgid = 0;
    new_task->sid = 0;
    new_task->interrupt_wait_queue = NULL;
    new_task->state = TASK_STATE_READY;
    new_task->exit_complete = false;
    new_task->termination_signal = 0;
    new_task->io_wait.refs = 0;
    new_task->io_wait.timer_done = 1;
    new_task->io_wait.wq = NULL;
    INIT_LIST_HEAD(&new_task->io_wait.expired_item);
    INIT_LIST_HEAD(&new_task->io_wait.timer.list_item);
    INIT_LIST_HEAD(&new_task->io_wait.timer.in_task_item);
    new_task->slice_remaining_ns = 0;
    new_task->sched_timer_queued = false;
    INIT_LIST_HEAD(&new_task->sched_timer.list_item);
    INIT_LIST_HEAD(&new_task->sched_timer.in_task_item);
    /* start up 栈空间 */
    registers_t *reg = (void *)((uint64_t)new_task + DEFAULT_PCB_SIZE - sizeof(registers_t));
    task_start_t *task_start = (void *)((uint64_t)new_task + DEFAULT_PCB_SIZE - (sizeof(registers_t) + sizeof(task_start_t)));
    memset(task_start, 0, sizeof(registers_t) + sizeof(task_start_t));
    
    task_start->ret = (uint64_t)asm_task_start_go_out;
    if (is_ker){
        reg->cs = SELECTOR_KERNEL_CS;
        reg->ds = reg->es = reg->ss = SELECTOR_KERNEL_DS;
        reg->rflags = 0x202;
        reg->rip = (uint64_t)addr;
    }else{
        reg->cs = SELECTOR_APPLICATION_CS;
        reg->ds = reg->es = reg->ss = SELECTOR_APPLICATION_DS;
        reg->rflags = 0x202;
        reg->rip = 0;
    }
    
    reg->rsp = (uint64_t)new_task + DEFAULT_PCB_SIZE;
    reg->rdi = (uint64_t)arg;

    new_task->rsp = (uint64_t)task_start;
    return new_task;
}

/* Publish only after the caller has filled any task-specific fields. */
static void publish_task(pcb_t *new_task)
{
    spin_lock_preempt(&task_manager.id_lock);
    new_task->pid = task_manager.next_free_id;
    task_manager.next_free_id++;
    if (!new_task->pgid)
        new_task->pgid = new_task->parent ?
                         __atomic_load_n(&new_task->parent->pgid,
                                         __ATOMIC_ACQUIRE) :
                         new_task->pid;
    if (!new_task->sid)
        new_task->sid = new_task->parent ?
                        __atomic_load_n(&new_task->parent->sid,
                                        __ATOMIC_ACQUIRE) :
                        new_task->pid;
    if (task_manager.next_free_id == (uint64_t)-1L){
        halt();
    }
    spin_list_add_tail(&new_task->all_list, &task_manager.all_list);
    spin_unlock_preempt(&task_manager.id_lock);
    if (new_task->parent) {
        spin_lock(&task_manager.parent_lock);
        spin_list_add_tail(&new_task->child_list_item, &new_task->parent->childs);
        spin_unlock(&task_manager.parent_lock);
    }
}

static inline bool ready_linked(pcb_t *task)
{
    return task->ready_list_item.next != &task->ready_list_item;
}

static void add_to_cpu_n_ready_list(pcb_t *task,uint32_t n){
    if (n >= cpus->total_num){
        halt();
    }
    /* The reserved debug CPU never runs scheduled tasks. */
    if (cpus->items[n].debug_core)
        n = 0;
    task->cpuid = n;
    spin_list_head_t *tar_ready_list = &cpus->items[n].ready_list;
    spin_lock(&tar_ready_list->lock);
    //list_add_tail(&task->ready_list_item,&tar_ready_list->list);
    if (!ready_linked(task)) {
        list_add(&task->ready_list_item,&tar_ready_list->list);
        cpus->items[n].total_ready_num++;
    }
    spin_unlock(&tar_ready_list->lock);
}

static inline void switch_cr3_if_needed(pcb_t *will_run)
{
    uint64_t current_cr3;
    uint64_t new_cr3 = (uint64_t)easy_linear2phy(will_run->cr3);
    __asm__ __volatile__ (
        "mov %%cr3, %0"
        : "=r"(current_cr3)
        :
        : "memory"
    );
    if (current_cr3 == new_cr3)
        return;
    __asm__ __volatile__ (
        "mov %0, %%cr3"
        :
        : "r"(new_cr3)
        : "memory"
    );
}

static void handle_fpu_sse(pcb_t *prev){
    if (prev->fpu.fpu_dirty) {
        // 保存当前 FPU 状态到 prev 的 PCB
        asm volatile ("fxsave %0" : "=m" (prev->fpu.fpu_save_area) :: "memory");
        prev->fpu.fpu_dirty = false;            // 清除脏标志
    }
    uint64_t cr0 = read_cr0();
    cr0 |= CR0_TS;
    write_cr0(cr0);
}

static void sample_io_wakeup_run(CPU_ITEM *cpu, pcb_t *task)
{
    if (!task->io_wakeup_sampled)
        return;
    task->io_wakeup_sampled = 0;
    uint64_t delta = hpet_elapsed_ticks(task->io_wakeup_stamp,
                                         hpet_counter_now());
    __atomic_fetch_add(&cpu->io_wakeup_samples, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&cpu->io_wakeup_latency_ticks, delta,
                       __ATOMIC_RELAXED);
    uint64_t old = __atomic_load_n(&cpu->io_wakeup_latency_max_ticks,
                                    __ATOMIC_RELAXED);
    if (delta > old)
        __atomic_store_n(&cpu->io_wakeup_latency_max_ticks, delta,
                         __ATOMIC_RELAXED);
}

static uint64_t hpet_ticks_to_ns(uint64_t ticks)
{
    uint64_t freq = hpet_counter_frequency_hz();
    if (!freq)
        return 0;
    uint64_t seconds = ticks / freq;
    uint64_t remainder = ticks % freq;
    return seconds * 1000000000ULL +
           (remainder * 1000000000ULL) / freq;
}

static void task_account_runtime(pcb_t *task, uint64_t now)
{
    if (!task || !task->run_start_hpet)
        return;
    task->cpu_hpet_ticks += hpet_elapsed_ticks(task->run_start_hpet, now);
    task->run_start_hpet = 0;
}

void syscall_account_enter(void)
{
    pcb_t *task = get_current();
    if (!task || task->is_ker || task->in_syscall)
        return;
    task->in_syscall = true;
    task->syscall_run_start_hpet = hpet_counter_now();
}

void syscall_account_exit(void)
{
    tlb_safe_point();
    pcb_t *task = get_current();
    if (!task || !task->in_syscall)
        return;
    if (task->syscall_run_start_hpet)
        task->sys_hpet_ticks += hpet_elapsed_ticks(
            task->syscall_run_start_hpet, hpet_counter_now());
    task->syscall_run_start_hpet = 0;
    task->in_syscall = false;
}

static void prepare_io_wakeup(pcb_t *task)
{
    CPU_ITEM *cpu = &cpus->items[task->cpuid];
    uint64_t seen = __atomic_add_fetch(&cpu->io_wakeup_seen, 1,
                                       __ATOMIC_RELAXED);
    task->io_wakeup_sampled = (seen & 63U) == 1;
    if (task->io_wakeup_sampled)
        task->io_wakeup_stamp = hpet_counter_now();
}

int sys_get_cpu_time(uint64_t *self_user_ns, uint64_t *self_sys_ns,
                     uint64_t *child_user_ns, uint64_t *child_sys_ns)
{
    pcb_t *current = get_current();
    if (!current)
        return OS_ERR_INVALID;
    if (!self_user_ns || !self_sys_ns || !child_user_ns || !child_sys_ns)
        return OS_ERR_BAD_ADDRESS;
    uint64_t now = hpet_counter_now();
    uint64_t self_total = current->cpu_hpet_ticks;
    uint64_t self_sys = current->sys_hpet_ticks;
    if (current->run_start_hpet)
        self_total += hpet_elapsed_ticks(current->run_start_hpet, now);
    if (current->in_syscall && current->syscall_run_start_hpet)
        self_sys += hpet_elapsed_ticks(current->syscall_run_start_hpet, now);
    if (self_sys > self_total)
        self_sys = self_total;
    uint64_t child_sys = current->child_sys_hpet_ticks;
    uint64_t child_total = current->child_cpu_hpet_ticks;
    if (child_sys > child_total)
        child_sys = child_total;
    *self_user_ns = hpet_ticks_to_ns(self_total - self_sys);
    *self_sys_ns = hpet_ticks_to_ns(self_sys);
    *child_user_ns = hpet_ticks_to_ns(child_total - child_sys);
    *child_sys_ns = hpet_ticks_to_ns(child_sys);
    return 0;
}

static void sched_timer_remove(CPU_ITEM *cpu, pcb_t *task)
{
    if (!task->sched_timer_queued)
        return;
    spin_lock(&cpu->timer_list.lock);
    if (task->sched_timer_queued) {
        list_del_init(&task->sched_timer.list_item);
        task->sched_timer_queued = false;
    }
    spin_unlock(&cpu->timer_list.lock);
    uint64_t now = hpet_time_ns();
    if (task->sched_timer.deadline_ns > now)
        task->slice_remaining_ns = task->sched_timer.deadline_ns - now;
    else
        task->slice_remaining_ns = 0;
}

static void sched_timer_install(CPU_ITEM *cpu, pcb_t *task, uint64_t now)
{
    if (task == cpu->idle)
        return;
    if (task->sched_timer_queued)
        sched_timer_remove(cpu, task);
    if (!task->slice_remaining_ns)
        task->slice_remaining_ns = SCHED_QUANTUM_NS;
    task->sched_timer.deadline_ns = now + task->slice_remaining_ns;
    task->sched_timer.period_ns = 0;
    task->sched_timer.timer_type = TIMER_TASK_SCHED;
    task->sched_timer.task = task;
    task->sched_timer.signal = 0;
    task->sched_timer.owner_cpu = cpu->logic_id;
    INIT_LIST_HEAD(&task->sched_timer.list_item);
    spin_lock(&cpu->timer_list.lock);
    timer_list_insert(cpu, &task->sched_timer);
    spin_unlock(&cpu->timer_list.lock);
    task->sched_timer_queued = true;
}

static void switch_user_bases(pcb_t *old, pcb_t *next)
{
    old->user_gs_base = msr_read(IA32_KERNEL_GS_BASE);
    old->user_fs_base = msr_read(IA32_FS_BASE);
    msr_write(IA32_KERNEL_GS_BASE, next->user_gs_base);
    msr_write(IA32_FS_BASE, next->user_fs_base);
}

void __schedule_locked(uint8_t intr){
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *item = &cpus->items[id];
    pcb_t *will_run,*before_run = item->now_running;
    item->debug_sched_stage = 1;
    for (;;) {
        if (item->ready_list.list.next == &item->ready_list.list) {
            will_run = item->idle;
            break;
        }
        list_head_t *next_ = item->ready_list.list.next;
        list_del_init(next_);
        item->total_ready_num--;
        will_run = container_of(next_, pcb_t, ready_list_item);
        if (will_run == item->idle || will_run->state == TASK_STATE_READY)
            break;
        /* A stale/sleep state must never be selected as runnable. */
    }
    item->debug_sched_stage = 2;
    item->debug_will_ptr = (uint64_t)(uintptr_t)will_run;
    item->debug_will_pid = will_run->pid;
    item->debug_will_state = (uint32_t)will_run->state;
    if (before_run != will_run)
        handle_fpu_sse(before_run);
    item->debug_sched_stage = 3;
    uint64_t account_now = hpet_counter_now();
    if (before_run->in_syscall && before_run->syscall_run_start_hpet) {
        before_run->sys_hpet_ticks += hpet_elapsed_ticks(
            before_run->syscall_run_start_hpet, account_now);
        before_run->syscall_run_start_hpet = 0;
    }
    task_account_runtime(before_run, account_now);
    if (will_run != item->idle) {
        will_run->run_start_hpet = account_now;
        if (will_run->in_syscall)
            will_run->syscall_run_start_hpet = account_now;
    }
    switch_cr3_if_needed(will_run);
    tlb_safe_point();
    item->debug_sched_stage = 4;
    sample_io_wakeup_run(item, will_run);
    will_run->cpuid = id;
    sched_timer_install(item, will_run, hpet_time_ns());
    arm_tsc_timer(item);
    item->now_running = will_run;
    __atomic_store_n(&item->idle_hint, will_run == item->idle,
                     __ATOMIC_RELEASE);
    will_run->state = TASK_STATE_RUNNING;
    item->debug_sched_stage = 5;
    item->tss->rsp0 = (uint64_t)will_run + DEFAULT_PCB_SIZE;
    switch_user_bases(before_run, will_run);
    item->debug_sched_stage = 6;
    task_switch_unlock(before_run,will_run,&item->ready_list.lock,
                       &before_run->preempt_num,
                       before_run->state == TASK_EXITING);
    item->debug_sched_stage = 7;
    io_set_intr(intr);
}

void __schedule_other_locked(spinlock_t *wq_lock){
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *item = &cpus->items[id];
    pcb_t *will_run,*before_run = item->now_running;
    item->debug_sched_stage = 10;

    /* A timer IRQ can run between the caller's decision to sleep and this
     * handoff.  It may already have queued the current task; a sleeping task
     * must not remain on a ready list. */
    spin_lock(&item->ready_list.lock);
    if (before_run->ready_list_item.next != &before_run->ready_list_item) {
        list_del_init(&before_run->ready_list_item);
        if (item->total_ready_num)
            item->total_ready_num--;
    }
    spin_unlock(&item->ready_list.lock);
    item->debug_sched_stage = 11;
    sched_timer_remove(item, before_run);
    item->debug_sched_stage = 12;
    spin_lock(&item->ready_list.lock);
    for (;;) {
        if (item->ready_list.list.next == &item->ready_list.list) {
            will_run = item->idle;
            break;
        }
        list_head_t *next_ = item->ready_list.list.next;
        list_del_init(next_);
        item->total_ready_num--;
        will_run = container_of(next_, pcb_t, ready_list_item);
        if (will_run == item->idle || will_run->state == TASK_STATE_READY)
            break;
        /* A stale/sleep state must never be selected as runnable. */
    }
    item->debug_sched_stage = 13;
    if (before_run != will_run)
        handle_fpu_sse(before_run);
    uint64_t account_now = hpet_counter_now();
    if (before_run->in_syscall && before_run->syscall_run_start_hpet) {
        before_run->sys_hpet_ticks += hpet_elapsed_ticks(
            before_run->syscall_run_start_hpet, account_now);
        before_run->syscall_run_start_hpet = 0;
    }
    task_account_runtime(before_run, account_now);
    if (will_run != item->idle) {
        will_run->run_start_hpet = account_now;
        if (will_run->in_syscall)
            will_run->syscall_run_start_hpet = account_now;
    }
    switch_cr3_if_needed(will_run);
    tlb_safe_point();
    sample_io_wakeup_run(item, will_run);
    will_run->cpuid = id;
    sched_timer_install(item, will_run, hpet_time_ns());
    arm_tsc_timer(item);
    item->debug_sched_stage = 14;
    item->now_running = will_run;
    __atomic_store_n(&item->idle_hint, will_run == item->idle,
                     __ATOMIC_RELEASE);
    will_run->state = TASK_STATE_RUNNING;
    item->tss->rsp0 = (uint64_t)will_run + DEFAULT_PCB_SIZE;
    switch_user_bases(before_run, will_run);
    item->debug_sched_stage = 15;
    task_switch_double_unlock(before_run,will_run,&item->ready_list.lock,&before_run->preempt_num,wq_lock);
    io_set_intr(intr);
}

void schedule(void){
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    spin_lock(&cpu->ready_list.lock);
    __schedule_locked(intr);
}

static inline _Noreturn void schedule_exit(int exit_status){
    // 从设置 EXITING 到切栈不能被本地时钟中断抢占。
    uint8_t intr = io_cli();
    uint32_t cpu_id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[cpu_id];
    pcb_t *task = cpu->now_running;
    task->exit_status = exit_status;
    task->state = TASK_EXITING;
    spin_lock(&cpu->ready_list.lock);
    __schedule_locked(intr);
    __builtin_unreachable();
}

static void reparent_children(pcb_t *task)
{
    if (task == pcb_of_init)
        halt();
    spin_lock(&task_manager.parent_lock);
    spin_lock(&task->childs.lock);
    spin_lock(&pcb_of_init->childs.lock);
    bool moved = !list_empty(&task->childs.list);
    list_head_t *pos;
    list_for_each(pos, &task->childs.list) {
        pcb_t *child = container_of(pos, pcb_t, child_list_item);
        child->parent = pcb_of_init;
    }
    list_splice_init(&task->childs.list, &pcb_of_init->childs.list);
    spin_unlock(&pcb_of_init->childs.lock);
    spin_unlock(&task->childs.lock);
    spin_unlock(&task_manager.parent_lock);
    if (moved)
        wake_up_all(&pcb_of_init->wait_queue);
}

/* Called on the next task's stack, before that task resumes. */
void task_switch_complete_exit(pcb_t *old)
{
    if (old->state != TASK_EXITING)
        return;
    // 父任务在公布自己的 zombie 状态前必须先在此锁下改挂子任务。
    spin_lock(&task_manager.parent_lock);
    pcb_t *parent = old->parent;
    if (!parent)
        halt();
    spin_lock(&parent->childs.lock);
    old->state = TASK_ZOMBIE;
    old->exit_complete = true;
    parent->child_cpu_hpet_ticks += old->cpu_hpet_ticks;
    parent->child_sys_hpet_ticks += old->sys_hpet_ticks;
    spin_unlock(&parent->childs.lock);
    /* The child remains referenced by parent->childs under parent_lock. */
    signal_queue(parent, SIGCHLD);
    /* No further access to old: waitpid may now reclaim its PCB. */
    wake_up_all(&parent->wait_queue);
    spin_unlock(&task_manager.parent_lock);
}

_Noreturn void cpu_task_start(void){
    uint32_t id = get_logic_cpu_id();
    cpus->items[id].now_running = cpus->items[id].idle;
    __atomic_store_n(&cpus->items[id].idle_hint, 1, __ATOMIC_RELEASE);
    arm_tsc_timer(&cpus->items[id]);
    asm_task_start(cpus->items[id].idle->rsp);
}

static void discard_task_timers(CPU_ITEM *cpu, pcb_t *task)
{
    list_head_t retired;
    INIT_LIST_HEAD(&retired);
    spin_lock(&cpu->timer_list.lock);
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &task->timers.list) {
        timer_t *timer = container_of(pos, timer_t, in_task_item);
        list_del_init(&timer->in_task_item);
        list_del_init(&timer->list_item);
        if (timer->timer_type == TIMER_POSIX) {
            /* The timer is embedded in pcb->posix_timers/real_timer and
             * must not be kfree()d here. */
            posix_timer_t *pt = container_of(timer, posix_timer_t, timer);
            pt->armed = false;
            continue;
        }
        list_add_tail(&timer->list_item, &retired);
    }
    spin_unlock(&cpu->timer_list.lock);
    list_for_each_safe(pos, next, &retired) {
        list_del_init(pos);
        kfree(container_of(pos, timer_t, list_item));
    }
}

_Noreturn void sys_exit(int exit_status){
    /* 关中断,获取锁,去掉所有时钟 */
    uint8_t intr = io_cli();
    uint32_t cpu_id = get_logic_cpu_id();
    CPU_ITEM *this_cpu = &cpus->items[cpu_id];
    pcb_t *task = this_cpu->now_running;
    discard_task_timers(this_cpu, task);
    io_set_intr(intr);

    pty_restore_task_mode(task);
    
    reparent_children(task);
    /* Close in the exiting task, before publishing zombie completion.
     * A parent may read a pipe until EOF before calling waitpid; leaving
     * the child's writer open until free_task would deadlock that order. */
    for (int i = 0; i < NR_OPEN_DEFAULT; i++) {
        if (task->fds[i].file)
            fd_close(task, i);
    }
    schedule_exit(exit_status);
}

_Noreturn void sys_exit_signal(int signum)
{
    get_current()->termination_signal = signum;
    sys_exit(128 + signum);
}

static int waitpid_impl(int pid, int *status, bool nonblock, bool posix_status)
{
    uint32_t cpu_id = get_logic_cpu_id();
    CPU_ITEM *this_cpu = &cpus->items[cpu_id];
    pcb_t *now_pcb = this_cpu->now_running;
    if (status && !user_buffer_accessible(now_pcb->cr3, status,
                                          sizeof(*status), true))
        return OS_ERR_BAD_ADDRESS;
    while (1) {
        uint8_t intr = io_cli();
        spin_lock(&now_pcb->childs.lock);
        bool has_match = false;
        list_head_t *entry;
        list_for_each(entry, &now_pcb->childs.list) {
            pcb_t *child = container_of(entry, pcb_t, child_list_item);
            if (pid == -1 || child->pid == pid) {
                has_match = true;
                /* Scheduler states change under other locks; exit_complete
                 * is published under this child's parent list lock. */
                if (child->exit_complete) {
                    int exit_code = child->exit_status;
                    int termination_signal = child->termination_signal;
                    int child_pid = child->pid;
                    list_del_init(&child->child_list_item);
                    spin_unlock(&now_pcb->childs.lock);
                    io_set_intr(intr);
                    int user_status = posix_status ?
                        (termination_signal ? termination_signal :
                         ((exit_code & 0xff) << 8)) : exit_code;
                    int copy_error = status ?
                        copy_to_user(status, &user_status, sizeof(user_status)) : 0;
                    free_task(child);
                    return copy_error < 0 ? copy_error : child_pid;
                }
            }
        }
        if (!has_match) {
            spin_unlock(&now_pcb->childs.lock);
            io_set_intr(intr);
            return OS_ERR_NO_CHILD;
        }
        if (nonblock) {
            spin_unlock(&now_pcb->childs.lock);
            io_set_intr(intr);
            return 0;
        }
        // Hold both locks until this task is on the wait queue. An exiting
        // child cannot mark itself zombie between the scan and the enqueue.
        spin_lock(&now_pcb->wait_queue.lock);
        spin_unlock(&now_pcb->childs.lock);
        bool interrupted = sleep_on_interruptible_locked(&now_pcb->wait_queue);
        io_set_intr(intr);
        if (interrupted) return OS_ERR_INTERRUPTED;
    }
}

int sys_waitpid(int pid, int *status)
{
    return waitpid_impl(pid, status, false, false);
}

int sys_waitpid_nonblock(int pid, int *status)
{
    return waitpid_impl(pid, status, true, false);
}

int sys_waitpid_posix(int pid, int *status, int options)
{
    if (options & ~1) return OS_ERR_INVALID; /* WNOHANG */
    return waitpid_impl(pid, status, options & 1, true);
}

/* A parent may request termination only for its own user child. The target
 * exits at a syscall return, after releasing any locks held by that call. */
int sys_terminate_child(int pid)
{
    if (pid <= 0)
        return OS_ERR_INVALID;
    pcb_t *parent = get_current();
    spin_lock(&parent->childs.lock);
    list_head_t *entry;
    list_for_each(entry, &parent->childs.list) {
        pcb_t *child = container_of(entry, pcb_t, child_list_item);
        if (child->pid == pid && !child->is_ker && !child->exit_complete) {
            __atomic_store_n(&child->terminate_requested, true, __ATOMIC_RELEASE);
            spin_unlock(&parent->childs.lock);
            return 0;
        }
    }
    spin_unlock(&parent->childs.lock);
    return OS_ERR_NO_CHILD;
}

void task_check_termination(void)
{
    pcb_t *task = get_current();
    if (!task->is_ker &&
        __atomic_load_n(&task->terminate_requested, __ATOMIC_ACQUIRE))
        sys_exit_signal(SIGTERM);
}

pcb_t *get_current(void){
    pcb_t *current;
    __asm__ __volatile__("movq %%gs:%c1, %0"
                         : "=r"(current)
                         : "i"(offsetof(CPU_ITEM, now_running)));
    return current;
}

void task_wakeup_notify(uint32_t cpu_id, bool io_completion)
{
    if (cpu_id >= cpus->total_num)
        return;
    CPU_ITEM *cpu = &cpus->items[cpu_id];
    if (!io_completion &&
        !__atomic_load_n(&cpu->idle_hint, __ATOMIC_ACQUIRE))
        return;
    uint32_t bit = io_completion ? RESCHED_WAKE_IO : RESCHED_WAKE_IDLE;
    uint32_t old = __atomic_fetch_or(&cpu->resched_flags, bit,
                                     __ATOMIC_ACQ_REL);
    if (!(old & bit) && cpu_id != get_logic_cpu_id())
        (void)apic_send_resched_ipi(cpu_id);
}

static void put_to_ready_list_first_kind(pcb_t *task, bool io_completion)
{
    uint32_t cpuid = task->cpuid;
    CPU_ITEM *cpu = &cpus->items[cpuid];
    if (io_completion)
        prepare_io_wakeup(task);
    spin_lock(&cpu->ready_list.lock);
    task->state = TASK_STATE_READY;
    if (!ready_linked(task)) {
        list_add(&task->ready_list_item,&cpu->ready_list.list);
        cpu->total_ready_num++;
    }
    spin_unlock(&cpu->ready_list.lock);
    /* The task and its queue entry are visible before notifying the CPU. */
    task_wakeup_notify(cpuid, io_completion);
}

void put_to_ready_list_first(pcb_t *task)
{
    put_to_ready_list_first_kind(task, false);
}

void put_to_ready_list_first_io(pcb_t *task)
{
    put_to_ready_list_first_kind(task, true);
}

/* Called with interrupts disabled, after the hardware handler released its
 * device locks and acknowledged the interrupt. */
void irq_exit_resched(void)
{
    tlb_safe_point();
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];
    if (cpu->debug_core)
        return;
    pcb_t *current = cpu->now_running;
    if (__atomic_load_n(&current->preempt_num, __ATOMIC_RELAXED) != 0) {
        __atomic_store_n(&cpu->resched_flags, 0, __ATOMIC_RELEASE);
        __atomic_store_n(&cpu->need_yield, 1, __ATOMIC_RELEASE);
        return;
    }
    uint32_t flags = __atomic_exchange_n(&cpu->resched_flags, 0,
                                          __ATOMIC_ACQ_REL);
    if (!flags)
        return;
    if (current != cpu->idle && !(flags & RESCHED_WAKE_IO))
        return;
    if (current != cpu->idle && cpu->io_preempt_used) {
        __atomic_fetch_or(&cpu->resched_flags, RESCHED_WAKE_IO,
                          __ATOMIC_RELEASE);
        return;
    }
    spin_lock(&cpu->ready_list.lock);
    if (list_empty(&cpu->ready_list.list)) {
        spin_unlock(&cpu->ready_list.lock);
        return;
    }
    if (current != cpu->idle) {
        cpu->io_preempt_used = 1;
        __atomic_fetch_add(&cpu->io_preemptions, 1, __ATOMIC_RELAXED);
        current->state = TASK_STATE_READY;
        if (!ready_linked(current)) {
            list_add_tail(&current->ready_list_item, &cpu->ready_list.list);
            cpu->total_ready_num++;
        }
        /* Preserve the interrupted task's remaining ticks. */
    } else {
        __atomic_fetch_add(&cpu->idle_wakeups, 1, __ATOMIC_RELAXED);
    }
    __schedule_locked(0);
}

bool try_put_to_ready_list_first_irq(pcb_t *task)
{
    CPU_ITEM *cpu = &cpus->items[task->cpuid];
    if (!spin_trylock(&cpu->ready_list.lock))
        return false;
    prepare_io_wakeup(task);
    /* The caller holds the wait-queue lock until after this task is ready. */
    list_del_init(&task->wait_list_item);
    task->state = TASK_STATE_READY;
    if (!ready_linked(task)) {
        list_add(&task->ready_list_item, &cpu->ready_list.list);
        cpu->total_ready_num++;
    }
    spin_unlock(&cpu->ready_list.lock);
    return true;
}

static void free_task(pcb_t *task){
    /* A wait timer points into io_wait.  Releasing the PCB while the timer
     * handler still owns a reference is a use-after-free. */
    if (task->io_wait.refs != 0 ||
        !__atomic_load_n(&task->io_wait.timer_done, __ATOMIC_ACQUIRE) ||
        task->io_wait.timer.list_item.next != &task->io_wait.timer.list_item ||
        task->wait_list_item.next != &task->wait_list_item ||
        task->interrupt_wait_queue != NULL ||
        !list_empty(&task->timers.list))
        panic("free_task pid=%d cpu=%u refs=%u done=%u waitlink=%u intwq=%p timers=%u",
              task->pid, task->cpuid, task->io_wait.refs,
              task->io_wait.timer_done,
              task->wait_list_item.next != &task->wait_list_item,
              task->interrupt_wait_queue, !list_empty(&task->timers.list));
    /* A task can be woken while another path is completing its exit.  Never
     * leave a freed PCB linked in a per-CPU ready queue; a later schedule
     * would follow a stale list node. */
    if (task->cpuid < cpus->total_num) {
        CPU_ITEM *cpu = &cpus->items[task->cpuid];
        spin_lock(&cpu->ready_list.lock);
        if (task->ready_list_item.next != &task->ready_list_item) {
            list_del_init(&task->ready_list_item);
            if (cpu->total_ready_num)
                cpu->total_ready_num--;
        }
        spin_unlock(&cpu->ready_list.lock);
        /* Order: ready -> timer.  A timer interrupt that still references
         * this task must be gone before the PCB is released. */
        if (task->sched_timer_queued)
            sched_timer_remove(cpu, task);
    }
    spin_lock(&task_manager.all_list.lock);
    list_del_init(&task->all_list);
    spin_unlock(&task_manager.all_list.lock);
    /* A kernel thread may own a new user page table while exec is loading. */
    vm_free_regions(task->vm_regions, task->cr3);
    if (task->cr3 != (uint64_t)vir_ptable4){
        free_ptable_and_mem(task->cr3);
    }
    /* Defensive cleanup for any descriptor left by an incomplete exit. */
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
    {
        fd_close(task,i);
    }
    // close cwd
    if (task->cwd) {
        exit_cwd(task->cwd);
    }
    if (task->root) {
        exit_cwd(task->root);
    }

    if (task->name)
        kfree(task->name);
    kfree(task);
}

int sys_brk(uint64_t new_break)
{
    pcb_t *task = get_current();
    if (task->is_ker)
        return OS_ERR_INVALID;
    if (new_break < USER_HEAP_START || new_break > USER_HEAP_END)
        return OS_ERR_NO_MEMORY;

    uint64_t old_break = task->user_brk;
    if (new_break < old_break) {
        uint64_t first = (new_break + 4095) & ~UINT64_C(4095);
        uint64_t end = (old_break + 4095) & ~UINT64_C(4095);
        unmap_user_range(first, end, task->cr3);
    }
    task->user_brk = new_break;
    return 0;
}

void sys_yield(void){
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    pcb_t *current = cpu->now_running;
    spin_lock(&cpu->ready_list.lock);
    current->state = TASK_STATE_READY;
    if (!ready_linked(current)) {
        list_add_tail(&current->ready_list_item,&cpu->ready_list.list);
        cpu->total_ready_num++;
    }
    __schedule_locked(intr);
}

void init_cwd_for_started_tasks(struct dentry *root){
    list_head_t *pos;
    int total_ref = 0;
    spin_lock(&task_manager.all_list.lock);
    list_for_each(pos,&task_manager.all_list.list)
        total_ref++;
    /* A task may use or release cwd as soon as its pointer is published. */
    atomic_add(total_ref * 2, &root->refcount);
    atomic_add(total_ref * 2, &root->in_mnt->fs_ref);
    list_for_each(pos,&task_manager.all_list.list){
        pcb_t *item = container_of(pos,pcb_t,all_list);
        item->cwd = root;
        item->root = root;
    }
    spin_unlock(&task_manager.all_list.lock);
}

/* Kernel services defaulted to CPU0, and every service manager/shell was
 * created from CPU0, so sleeping tasks all woke there.  Spread default
 * tasks round-robin across non-debug CPUs; explicit IRQ-affine callers keep
 * using kernel_thread_link_init_on_cpu(). */
static uint32_t default_task_cpu(void)
{
    static uint32_t cursor;
    uint32_t total = cpus->total_num;
    if (!total)
        return 0;
    for (uint32_t i = 0; i < total; i++) {
        uint32_t id = cursor++ % total;
        if (!cpus->items[id].debug_core)
            return id;
    }
    return 0;
}

int kernel_thread_default(char *name, void *addr,void *arg){
    pcb_t *new = kernel_thread(name,addr,get_current(),default_task_cpu(),arg);
    return new->pid;
}

int kernel_thread_link_init(char *name, void *addr,void *arg){
    pcb_t *new = kernel_thread(name,addr,pcb_of_init,default_task_cpu(),arg);
    return new->pid;
}

int kernel_thread_link_init_on_cpu(char *name, void *addr, void *arg,
                                   uint32_t cpu)
{
    pcb_t *new = kernel_thread(name, addr, pcb_of_init, cpu, arg);
    return new->pid;
}

#include "lib/elf.h"
_Noreturn void asm_execv_out(uint64_t a,uint64_t b,uint64_t c,uint64_t d,
                             uint64_t e);

/* Build both vectors in a temporary contiguous buffer. The user stack pages
 * are allocated separately so their ownership transfers with the page table. */
static int prepare_exec_args(char *area, char *const argv[],
                             char *const envp[], char ***argv_page,
                             char ***envp_page)
{
    if (!area || !argv)
        return -1;

    /* Reserve the unused first 4 KiB of AREA for measured lengths. The
     * strings and pointer arrays stay above this region by the byte limit. */
    _Static_assert(EXEC_ARG_AREA_SIZE - EXEC_ARG_BYTES_LIMIT >=
                   2 * EXEC_MAX_ARGS * sizeof(uint16_t),
                   "exec argument scratch overlaps copied arguments");
    uint16_t (*lengths)[EXEC_MAX_ARGS] = (void *)area;
    uint32_t counts[2] = {0, 0};
    char *const *vectors[2] = {argv, envp};
    uint32_t bytes = 0;
    for (unsigned v = 0; v < 2; v++) {
        if (!vectors[v]) continue;
        while (counts[v] < EXEC_MAX_ARGS && vectors[v][counts[v]]) {
            uint32_t max_length = EXEC_ARG_BYTES_LIMIT - bytes;
            uint32_t length = 0;
            while (length < max_length && vectors[v][counts[v]][length])
                length++;
            if (length == max_length) return -1;
            lengths[v][counts[v]++] = length + 1;
            bytes += length + 1;
        }
        if (counts[v] == EXEC_MAX_ARGS && vectors[v][counts[v]]) return -1;
    }

    uint32_t aligned_bytes = (bytes + EXEC_ARG_ALIGNMENT - 1) &
                             ~(EXEC_ARG_ALIGNMENT - 1);
    uint32_t pointer_bytes = (counts[0] + counts[1] + 2) * sizeof(char *);
    if (aligned_bytes + pointer_bytes >= EXEC_ARG_BYTES_LIMIT)
        return -1;

    char *pos = area + EXEC_ARG_AREA_SIZE;
    char **new_argv = (char **)(pos - aligned_bytes -
                                pointer_bytes);
    char **new_envp = new_argv + counts[0] + 1;
    char **dest[2] = {new_argv, new_envp};
    for (unsigned v = 0; v < 2; v++) {
        for (uint32_t i = 0; i < counts[v]; i++) {
            pos -= lengths[v][i];
            memcpy(pos, vectors[v][i], lengths[v][i]);
            dest[v][i] = (char *)((uintptr_t)pos - (uintptr_t)area +
                                  (VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_AREA_SIZE));
        }
        dest[v][counts[v]] = NULL;
    }
    *argv_page = new_argv;
    *envp_page = new_envp;
    memset(lengths, 0, 2 * EXEC_MAX_ARGS * sizeof(uint16_t));
    return 0;
}

#define EXEC_SHEBANG_MAX 256
#define EXEC_SHEBANG_DEPTH_MAX 4

/* Snapshot the user path before opening it, so the shebang script path and
 * the ELF path cannot change underneath the kernel. */
static int exec_path_copy(const char *path, char **out)
{
    size_t length = 0;
    while (length < USER_PATH_MAX_BYTES && path[length])
        length++;
    if (length == USER_PATH_MAX_BYTES)
        return OS_ERR_NAME_TOO_LONG;
    char *snapshot = kmalloc(length + 1);
    if (!snapshot)
        return OS_ERR_NO_MEMORY;
    memcpy(snapshot, path, length + 1);
    *out = snapshot;
    return 0;
}

/* Return 1 when the first file line is a shebang, 0 for an ordinary file,
 * or a negative OS error.  LINE is NUL terminated and has CR/LF removed. */
static int exec_read_shebang(int fd, char *line, size_t line_size)
{
    char buffer[EXEC_SHEBANG_MAX];
    ssize_t count = kernel_read(fd, buffer, sizeof(buffer) - 1);
    if (count < 0)
        return count;
    if (count < 2 || buffer[0] != '#' || buffer[1] != '!')
        return 0;

    size_t end = 0;
    while (end < (size_t)count && buffer[end] != '\n')
        end++;
    if (end >= line_size)
        return OS_ERR_TOO_LARGE;
    if (end == sizeof(buffer) - 1)
        return OS_ERR_TOO_LARGE;
    memcpy(line, buffer, end);
    line[end] = 0;
    if (end && line[end - 1] == '\r')
        line[--end] = 0;
    if (end < 3)
        return OS_ERR_BAD_FORMAT;
    return 1;
}

/* Build: interpreter [optional] script original-argv[1..]. */
static int exec_build_shebang(char *line, const char *script,
                              char *const argv[], char *new_argv[])
{
    char *p = line + 2;
    while (*p == ' ' || *p == '\t')
        p++;
    char *interp = p;
    while (*p && *p != ' ' && *p != '\t')
        p++;
    if (p == interp)
        return OS_ERR_BAD_FORMAT;
    if (*p)
        *p++ = 0;
    while (*p == ' ' || *p == '\t')
        p++;

    char *optional = NULL;
    if (*p) {
        optional = p;
        char *tail = p + strlen(p);
        while (tail > p && (tail[-1] == ' ' || tail[-1] == '\t'))
            *--tail = 0;
    }

    int argc = 0;
    new_argv[argc++] = interp;
    if (optional && *optional)
        new_argv[argc++] = optional;
    new_argv[argc++] = (char *)script;
    for (int i = 1; argv[i]; i++) {
        if (argc >= EXEC_MAX_ARGS)
            return OS_ERR_TOO_LARGE;
        new_argv[argc++] = argv[i];
    }
    new_argv[argc] = NULL;
    return 0;
}

int sys_execv(const char* path, char* const argv[])
{
    return sys_execve(path, argv, NULL);
}

int sys_execve(const char* path, char* const argv[], char* const envp[])
{
    if (!path || !argv)
        return OS_ERR_INVALID;

    char *path_copy = NULL;
    int copy_error = exec_path_copy(path, &path_copy);
    if (copy_error < 0)
        return copy_error;
    int fd = sys_open(path_copy, O_RDONLY, 0);
    if (fd < 0) {
        kfree(path_copy);
        return fd;
    }

    char *temp = kmalloc(EXEC_ARG_AREA_SIZE);
    /* Keep each parsed line alive: argv for the next interpreter points into
     * the previous line until prepare_exec_args copies the whole chain. */
    char *shebang = kmalloc(EXEC_SHEBANG_MAX *
                            (EXEC_SHEBANG_DEPTH_MAX + 1));
    if (!temp || !shebang) {
        kfree(temp);
        kfree(shebang);
        kfree(path_copy);
        sys_close(fd);
        return OS_ERR_NO_MEMORY;
    }
    memset(temp, 0, EXEC_ARG_AREA_SIZE);

    pcb_t *current = get_current();
    size_t depth = 0;
    /* Only the previous interpreter's argv is read while building the next.
     * Allocate the alternating vectors only for scripts; a normal ELF exec
     * needs no extra vector and must not reserve it on the kernel stack. */
    char **shebang_argv = NULL;
    char *const *exec_argv = argv;
    const char *script_path = path_copy;

    for (;;) {
        char *line = shebang + depth * EXEC_SHEBANG_MAX;
        int has_shebang = exec_read_shebang(fd, line, EXEC_SHEBANG_MAX);
        if (has_shebang < 0) {
            if (shebang_argv) kfree(shebang_argv);
            kfree(shebang);
            kfree(temp);
            kfree(path_copy);
            sys_close(fd);
            return has_shebang;
        }
        if (!has_shebang)
            break;
        if (depth >= EXEC_SHEBANG_DEPTH_MAX) {
            if (shebang_argv) kfree(shebang_argv);
            kfree(shebang);
            kfree(temp);
            kfree(path_copy);
            sys_close(fd);
            return OS_ERR_INVALID;
        }
        if (!shebang_argv) {
            shebang_argv = kmalloc(2 * (EXEC_MAX_ARGS + 1) * sizeof(char *));
            if (!shebang_argv) {
                kfree(shebang);
                kfree(temp);
                kfree(path_copy);
                sys_close(fd);
                return OS_ERR_NO_MEMORY;
            }
        }
        char **next_argv = shebang_argv +
                           (depth & 1) * (EXEC_MAX_ARGS + 1);
        int build_error = exec_build_shebang(line, script_path, exec_argv,
                                             next_argv);
        if (build_error < 0) {
            kfree(shebang_argv);
            kfree(shebang);
            kfree(temp);
            kfree(path_copy);
            sys_close(fd);
            return build_error;
        }
        exec_argv = next_argv;
        script_path = exec_argv[0];
        depth++;

        int interpreter_fd = sys_open(script_path, O_RDONLY, 0);
        if (interpreter_fd < 0) {
            kfree(shebang_argv);
            kfree(shebang);
            kfree(temp);
            kfree(path_copy);
            sys_close(fd);
            return interpreter_fd;
        }
        sys_close(fd);
        fd = interpreter_fd;
    }
    char **new_argv_page, **new_envp_page;
    int args_result = prepare_exec_args(temp, exec_argv, envp,
                                        &new_argv_page, &new_envp_page);
    if (shebang_argv) kfree(shebang_argv);
    if (args_result < 0) {
        kfree(shebang);
        kfree(temp);
        kfree(path_copy);
        sys_close(fd);
        return OS_ERR_TOO_LARGE;
    }
    uint64_t arg_base = VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_AREA_SIZE;
    uint64_t argv_user = (uint64_t)new_argv_page - (uint64_t)temp + arg_base;
    uint64_t envp_user = (uint64_t)new_envp_page - (uint64_t)temp + arg_base;
    kfree(shebang);

    if (sys_lseek(fd, 0, SEEK_SET) < 0) {
        kfree(temp);
        kfree(path_copy);
        sys_close(fd);
        return OS_ERR_IO;
    }

    int image_error = OS_ERR_UNCLASSIFIED;
    elf_image_t* image = elf_file_executable(fd, &image_error);
    if (!image) {
        sys_close(fd);
        kfree(temp);
        kfree(path_copy);
        return image_error;
    }

    void *arg_pages[EXEC_ARG_AREA_SIZE / 4096] = {0};
    for (size_t i = 0; i < EXEC_ARG_AREA_SIZE / 4096; i++) {
        arg_pages[i] = kmalloc(4096);
        if (!arg_pages[i]) {
            for (size_t j = 0; j < i; j++) kfree(arg_pages[j]);
            kfree(image);
            sys_close(fd);
            kfree(temp);
            kfree(path_copy);
            return OS_ERR_NO_MEMORY;
        }
        memcpy(arg_pages[i], temp + i * 4096, 4096);
    }
    kfree(temp);

    uint64_t cr3 = (uint64_t)kmalloc(4096);
    if (!cr3) {
        for (size_t i = 0; i < EXEC_ARG_AREA_SIZE / 4096; i++)
            kfree(arg_pages[i]);
        kfree(image);
        sys_close(fd);
        kfree(path_copy);
        return OS_ERR_NO_MEMORY;
    }
    memset((void *)cr3, 0, 2048);
    memcpy((void *)(cr3 + 2048), (void *)((uint64_t)vir_ptable4 + 2048), 2048);

    vm_region_t *old_regions = current->vm_regions;
    uint8_t intr = io_cli();
    if (current->cr3 != (uint64_t)vir_ptable4){
        uint64_t old_cr3 = current->cr3;
        current->cr3 = (uint64_t)vir_ptable4;
        // 旧页表仍在硬件 CR3 中时不能释放，否则分配器会复用正在使用的页。
        uint64_t kernel_cr3 = (uint64_t)easy_linear2phy(vir_ptable4);
        __asm__ __volatile__("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");
        io_set_intr(intr);
        current->vm_regions = NULL;
        vm_free_regions(old_regions, old_cr3);
        free_ptable_and_mem(old_cr3);
    }else{
        io_set_intr(intr);
    }
    uint64_t phy_cr3 = (uint64_t)easy_linear2phy(cr3);
    
    intr = io_cli();
    current->cr3 = cr3;
    current->user_brk = USER_HEAP_START;
    current->vm_regions = NULL;
    __asm__ __volatile__("mov %0, %%cr3" : : "r"(phy_cr3) : "memory");
    for (size_t i = 0; i < EXEC_ARG_AREA_SIZE / 4096; i++)
        put_page_4k((uint64_t)easy_linear2phy(arg_pages[i]),
                    VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_AREA_SIZE + i * 4096,
                    cr3, 1);
    io_set_intr(intr);

    int load_result = elf_file_copy(fd, image, cr3);
    uint64_t entry = image->header.elf_entry;
    kfree(image);
    sys_close(fd);
    if (load_result < 0)
        sys_exit(-1);

    /* POSIX close-on-exec: descriptors without FD_CLOEXEC survive exec. */
    for (uint32_t i = 0; i < NR_OPEN_DEFAULT; i++){
        if (current->fds[i].flags & FD_CLOEXEC)
            sys_close(i);
    }
    (void)io_cli();
    current->is_ker = false;
    current->last_connect_error_valid = 0;
    for (int i = 0; i < 32; i++)
        if (current->sig_handlers[i] != SIG_IGN)
            current->sig_handlers[i] = SIG_DFL;
    current->sig_restorer = 0;
    /* The signal mask belongs to the process and survives exec. */

    current->fpu.used_fpu = false;
    current->fpu.fpu_dirty = false;
    uint64_t cr0 = read_cr0();
    cr0 |= CR0_TS;
    write_cr0(cr0);
    
    posix_timers_discard(current);
    syscall_account_exit();
    kfree(path_copy);
    asm_execv_out(
        (uint64_t)current + DEFAULT_PCB_SIZE - sizeof(registers_t),
        argv_user - sizeof(uint64_t),
        entry,
        argv_user,
        envp_user
    );
}

/// @brief fork 一个子进程(对于用户进程)
/// @param rsp 内核栈在调用前的指针
/// @return 返回子进程编号
int fork_enter(unsigned long rsp)
{
    pcb_t* current = get_current();
    if (current->is_ker)
        return OS_ERR_INVALID;
    uint64_t* cr3 = kmalloc(4096);
    if (!cr3)
        return OS_ERR_NO_MEMORY;
    memset(cr3, 0, 2048);
    memcpy(cr3 + 256, vir_ptable4 + 256, 2048);

    vm_fork_lock();
    if (copy_pagetable_and_mem((uint64_t)cr3, current->cr3) < 0) {
        vm_fork_unlock();
        free_ptable_and_mem((uint64_t)cr3);
        return OS_ERR_NO_MEMORY;
    }

    vm_region_t *regions = vm_clone_regions(current->vm_regions,
                                             (uint64_t)cr3);
    vm_fork_unlock();
    if (current->vm_regions && !regions) {
        free_ptable_and_mem((uint64_t)cr3);
        return OS_ERR_NO_MEMORY;
    }

    pcb_t *child = put_thread(current->name,NULL,current,false,NULL);
    if (!child) {
        vm_free_regions(regions, (uint64_t)cr3);
        free_ptable_and_mem((uint64_t)cr3);
        return OS_ERR_NO_MEMORY;
    }
    child->cr3 = (uint64_t)cr3;
    child->user_brk = current->user_brk;
    child->vm_regions = regions;
    child->pgid = current->pgid;
    memcpy(child->sig_handlers, current->sig_handlers,
           sizeof(child->sig_handlers));
    child->sig_restorer = current->sig_restorer;
    child->sig_blocked = current->sig_blocked;

    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
    {
        child->fds[i].file = current->fds[i].file;
        child->fds[i].flags = current->fds[i].flags;
        if (current->fds[i].file){
            atomic_inc(&current->fds[i].file->refcount);
        }
    }

    if (current->fpu.used_fpu){
        if (current->fpu.fpu_dirty){
            asm volatile ("fxsave %0" : "=m" (current->fpu.fpu_save_area) :: "memory");
        }
        memcpy(child->fpu.fpu_save_area,current->fpu.fpu_save_area,512);
    }
    child->fpu.used_fpu = current->fpu.used_fpu;

    memcpy((void *)((uint64_t)child + sizeof(pcb_t)),(void *)((uint64_t)current + sizeof(pcb_t)),DEFAULT_PCB_SIZE - sizeof(pcb_t));    
    child->rsp = rsp - sizeof(task_start_t) - (uint64_t)current + (uint64_t)child;
    task_start_t *t_start = (void *)child->rsp;
    t_start->ret = (uint64_t)asm_fork_child_back;
    
    registers_t *regs = (void *)(t_start + 1);
    regs->rax = 0;

    /* Forked services and shells should not all inherit CPU0. */
    uint32_t child_cpu = default_task_cpu();
    child->cpuid = child_cpu;
    publish_task(child);
    int ret = child->pid;
    add_to_cpu_n_ready_list(child, child_cpu);

    return ret;
}
