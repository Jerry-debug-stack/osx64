#include "task.h"
#include "const.h"
#include "exec_args.h"
#include "uconst.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "machine/cpu.h"
#include "machine/apic.h"
#include "lib/io.h"
#include "lib/timer.h"
#include "fs/fs.h"
#include "fs/pty.h"
#include "fs/fcntl.h"
#include "user_layout.h"

extern GLOBAL_CPU *cpus;

#define RESCHED_WAKE_IDLE 1U
#define RESCHED_WAKE_IO 2U

extern void asm_task_start_go_out(void);
extern void task_switch_unlock(pcb_t *old,pcb_t *new,spinlock_t *lock,
                               int *preempt_count, bool finishing_exit);
extern void task_switch_double_unlock(pcb_t *old,pcb_t *new,spinlock_t *lock, int *preempt_count,spinlock_t *wq_lock);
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
    new_task->cr3 = (uint64_t)vir_ptable4;
    new_task->user_brk = USER_HEAP_START;
    new_task->cpuid = 0;
    new_task->preempt_count = 0;
    new_task->io_wakeup_sampled = 0;
    new_task->io_wakeup_stamp = 0;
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
        getin_cwd(parent->cwd);
        new_task->parent = parent;
    }
    else
    {
        new_task->cwd = NULL;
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
    new_task->interrupt_wait_queue = NULL;
    new_task->state = TASK_STATE_READY;
    new_task->exit_complete = false;
    new_task->termination_signal = 0;
    new_task->ticks = DEFUALT_TICKS;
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
    spin_lock(&task_manager.id_lock);
    new_task->pid = task_manager.next_free_id;
    task_manager.next_free_id++;
    if (!new_task->pgid)
        new_task->pgid = new_task->parent ?
                         __atomic_load_n(&new_task->parent->pgid,
                                         __ATOMIC_ACQUIRE) :
                         new_task->pid;
    if (task_manager.next_free_id == (uint64_t)-1L){
        halt();
    }
    spin_list_add_tail(&new_task->all_list, &task_manager.all_list);
    spin_unlock(&task_manager.id_lock);
    if (new_task->parent) {
        spin_lock(&task_manager.parent_lock);
        spin_list_add_tail(&new_task->child_list_item, &new_task->parent->childs);
        spin_unlock(&task_manager.parent_lock);
    }
}

static void add_to_cpu_n_ready_list(pcb_t *task,uint32_t n){
    if (n >= cpus->total_num){
        halt();
    }
    task->cpuid = n;
    spin_list_head_t *tar_ready_list = &cpus->items[n].ready_list;
    spin_lock(&tar_ready_list->lock);
    //list_add_tail(&task->ready_list_item,&tar_ready_list->list);
    list_add(&task->ready_list_item,&tar_ready_list->list);
    cpus->items[n].total_ready_num++;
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

static void prepare_io_wakeup(pcb_t *task)
{
    CPU_ITEM *cpu = &cpus->items[task->cpuid];
    uint64_t seen = __atomic_add_fetch(&cpu->io_wakeup_seen, 1,
                                       __ATOMIC_RELAXED);
    task->io_wakeup_sampled = (seen & 63U) == 1;
    if (task->io_wakeup_sampled)
        task->io_wakeup_stamp = hpet_counter_now();
}

void __schedule_locked(uint8_t intr){
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *item = &cpus->items[id];
    pcb_t *will_run,*before_run = item->now_running;
    if (item->ready_list.list.next != &item->ready_list.list){
        list_head_t* next_ = item->ready_list.list.next;
        list_del_init(next_);
        will_run = container_of(next_,pcb_t,ready_list_item);
        item->total_ready_num--;
    }else{
        will_run = item->idle;
    }
    if (before_run != will_run)
        handle_fpu_sse(before_run);
    switch_cr3_if_needed(will_run);
    sample_io_wakeup_run(item, will_run);
    will_run->cpuid = id;
    item->now_running = will_run;
    __atomic_store_n(&item->idle_hint, will_run == item->idle,
                     __ATOMIC_RELEASE);
    will_run->state = TASK_STATE_RUNNING;
    item->tss->rsp0 = (uint64_t)will_run + DEFAULT_PCB_SIZE;
    task_switch_unlock(before_run,will_run,&item->ready_list.lock,
                       &before_run->preempt_count,
                       before_run->state == TASK_EXITING);
    io_set_intr(intr);
}

void __schedule_other_locked(spinlock_t *wq_lock){
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *item = &cpus->items[id];
    pcb_t *will_run,*before_run = item->now_running;
    spin_lock(&item->ready_list.lock);
    if (item->ready_list.list.next != &item->ready_list.list){
        list_head_t* next_ = item->ready_list.list.next;
        list_del_init(next_);
        will_run = container_of(next_,pcb_t,ready_list_item);
        item->total_ready_num--;
    }else{
        will_run = item->idle;
    }
    if (before_run != will_run)
        handle_fpu_sse(before_run);
    switch_cr3_if_needed(will_run);
    sample_io_wakeup_run(item, will_run);
    will_run->cpuid = id;
    item->now_running = will_run;
    __atomic_store_n(&item->idle_hint, will_run == item->idle,
                     __ATOMIC_RELEASE);
    will_run->state = TASK_STATE_RUNNING;
    item->tss->rsp0 = (uint64_t)will_run + DEFAULT_PCB_SIZE;
    task_switch_double_unlock(before_run,will_run,&item->ready_list.lock,&before_run->preempt_count,wq_lock);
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
                    if (status)
                        *status = posix_status ?
                            (termination_signal ? termination_signal :
                             ((exit_code & 0xff) << 8)) : exit_code;
                    free_task(child);
                    return child_pid;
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
    uint32_t cpu_id = get_logic_cpu_id();
    CPU_ITEM *this_cpu = &cpus->items[cpu_id];
    return this_cpu->now_running;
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
    task->state = TASK_STATE_READY;
    spin_lock(&cpu->ready_list.lock);
    list_add(&task->ready_list_item,&cpu->ready_list.list);
    cpu->total_ready_num++;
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
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];
    pcb_t *current = cpu->now_running;
    if (__atomic_load_n(&current->preempt_count, __ATOMIC_RELAXED) != 0)
        return;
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
        list_add_tail(&current->ready_list_item, &cpu->ready_list.list);
        cpu->total_ready_num++;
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
    list_add(&task->ready_list_item, &cpu->ready_list.list);
    cpu->total_ready_num++;
    spin_unlock(&cpu->ready_list.lock);
    return true;
}

extern int fd_close(pcb_t *proc, int fd);

static void free_task(pcb_t *task){
    spin_lock(&task_manager.all_list.lock);
    list_del_init(&task->all_list);
    spin_unlock(&task_manager.all_list.lock);
    /* A kernel thread may own a new user page table while exec is loading. */
    if (task->cr3 != (uint64_t)vir_ptable4){
        free_ptable_and_mem(task->cr3);
    }
    // close all files
    for (int i = 0; i < NR_OPEN_DEFAULT; i++)
    {
        fd_close(task,i);
    }
    // close cwd
    if (task->cwd) {
        exit_cwd(task->cwd);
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
        for (uint64_t page = first; page < end; page += 4096)
            (void)unmap_page_4k(page, task->cr3);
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
    list_add_tail(&current->ready_list_item,&cpus->items[id].ready_list.list);
    cpu->total_ready_num++;
    __schedule_locked(intr);
}

void init_cwd_for_started_tasks(struct dentry *root){
    list_head_t *pos;
    int total_ref = 0;
    spin_lock(&task_manager.all_list.lock);
    list_for_each(pos,&task_manager.all_list.list)
        total_ref++;
    /* A task may use or release cwd as soon as its pointer is published. */
    atomic_add(total_ref,&root->refcount);
    atomic_add(total_ref,&root->in_mnt->fs_ref);
    list_for_each(pos,&task_manager.all_list.list){
        pcb_t *item = container_of(pos,pcb_t,all_list);
        item->cwd = root;
    }
    spin_unlock(&task_manager.all_list.lock);
}

int kernel_thread_default(char *name, void *addr,void *arg){
    pcb_t *new = kernel_thread(name,addr,get_current(),0,arg);
    return new->pid;
}

int kernel_thread_link_init(char *name, void *addr,void *arg){
    pcb_t *new = kernel_thread(name,addr,pcb_of_init,0,arg);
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

/* Copy both vectors into the same user stack page before replacing the address space. */
static int prepare_exec_args(char *page, char *const argv[],
                             char *const envp[], char ***argv_page,
                             char ***envp_page)
{
    if (!page || !argv)
        return -1;

    uint32_t lengths[2][EXEC_MAX_ARGS];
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

    char *pos = page + EXEC_ARG_PAGE_SIZE;
    char **new_argv = (char **)(pos - aligned_bytes -
                                pointer_bytes);
    char **new_envp = new_argv + counts[0] + 1;
    char **dest[2] = {new_argv, new_envp};
    for (unsigned v = 0; v < 2; v++) {
        for (uint32_t i = 0; i < counts[v]; i++) {
            pos -= lengths[v][i];
            memcpy(pos, vectors[v][i], lengths[v][i]);
            dest[v][i] = (char *)((uintptr_t)pos - (uintptr_t)page +
                                  (VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_PAGE_SIZE));
        }
        dest[v][counts[v]] = NULL;
    }
    *argv_page = new_argv;
    *envp_page = new_envp;
    return 0;
}

static int exec_open_path(const char *path)
{
    size_t length = 0;
    while (length < USER_PATH_MAX_BYTES && path[length])
        length++;
    if (length == USER_PATH_MAX_BYTES)
        return OS_ERR_TOO_LARGE;
    char *snapshot = kmalloc(length + 1);
    if (!snapshot)
        return OS_ERR_NO_MEMORY;
    memcpy(snapshot, path, length + 1);
    if (snapshot[length] != '\0') {
        kfree(snapshot);
        return OS_ERR_INVALID;
    }
    int fd = sys_open(snapshot, O_RDONLY, 0);
    kfree(snapshot);
    return fd;
}

int sys_execv(const char* path, char* const argv[])
{
    return sys_execve(path, argv, NULL);
}

int sys_execve(const char* path, char* const argv[], char* const envp[])
{
    if (!path || !argv)
        return OS_ERR_INVALID;
    char *temp = kmalloc(EXEC_ARG_PAGE_SIZE);
    if (!temp)
        return OS_ERR_NO_MEMORY;
    char **new_argv, **new_envp;
    if (prepare_exec_args(temp, argv, envp, &new_argv, &new_envp) < 0) {
        kfree(temp);
        return OS_ERR_TOO_LARGE;
    }
    pcb_t *current = get_current();
    int fd = exec_open_path(path);
    if (fd < 0){
        kfree(temp);
        return fd;
    }
    int image_error = OS_ERR_UNCLASSIFIED;
    elf_image_t* image = elf_file_executable(fd, &image_error);
    if (!image) {
        sys_close(fd);
        kfree(temp);
        return image_error;
    }

    uint64_t cr3 = (uint64_t)kmalloc(4096);
    if (!cr3) {
        kfree(image);
        sys_close(fd);
        kfree(temp);
        return OS_ERR_NO_MEMORY;
    }
    memset((void *)cr3, 0, 2048);
    memcpy((void *)(cr3 + 2048), (void *)((uint64_t)vir_ptable4 + 2048), 2048);

    uint8_t intr = io_cli();
    if (current->cr3 != (uint64_t)vir_ptable4){
        uint64_t old_cr3 = current->cr3;
        current->cr3 = (uint64_t)vir_ptable4;
        // 旧页表仍在硬件 CR3 中时不能释放，否则分配器会复用正在使用的页。
        uint64_t kernel_cr3 = (uint64_t)easy_linear2phy(vir_ptable4);
        __asm__ __volatile__("mov %0, %%cr3" : : "r"(kernel_cr3) : "memory");
        io_set_intr(intr);
        free_ptable_and_mem(old_cr3);
    }else{
        io_set_intr(intr);
    }
    uint64_t phy_cr3 = (uint64_t)easy_linear2phy(cr3);
    
    intr = io_cli();
    current->cr3 = cr3;
    current->user_brk = USER_HEAP_START;
    __asm__ __volatile__("mov %0, %%cr3" : : "r"(phy_cr3) : "memory");
    put_page_4k((uint64_t)easy_linear2phy(temp),VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_PAGE_SIZE,cr3,1);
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
    __atomic_store_n(&current->sig_blocked, 0, __ATOMIC_RELEASE);

    current->fpu.used_fpu = false;
    current->fpu.fpu_dirty = false;
    uint64_t cr0 = read_cr0();
    cr0 |= CR0_TS;
    write_cr0(cr0);
    
    asm_execv_out(
        (uint64_t)current + DEFAULT_PCB_SIZE - sizeof(registers_t),
        ((uint64_t)new_argv) - (uint64_t)temp + (VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_PAGE_SIZE) - sizeof(uint64_t),
        entry,
        ((uint64_t)new_argv) - (uint64_t)temp + (VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_PAGE_SIZE),
        ((uint64_t)new_envp) - (uint64_t)temp + (VIRTUAL_ADDR_USER_HIGHEST - EXEC_ARG_PAGE_SIZE)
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

    if (copy_pagetable_and_mem((uint64_t)cr3, current->cr3) < 0) {
        free_ptable_and_mem((uint64_t)cr3);
        return OS_ERR_NO_MEMORY;
    }

    pcb_t *child = put_thread(current->name,NULL,current,false,NULL);
    if (!child) {
        free_ptable_and_mem((uint64_t)cr3);
        return OS_ERR_NO_MEMORY;
    }
    child->cr3 = (uint64_t)cr3;
    child->user_brk = current->user_brk;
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

    publish_task(child);
    int ret = child->pid;
    add_to_cpu_n_ready_list(child,0);

    return ret;
}
