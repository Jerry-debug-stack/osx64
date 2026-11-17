#include <stdint.h>
#include "const.h"
#include "uconst.h"
#include "lib/timer.h"
#include "lib/wait_queue.h"
#include "lib/irq_event.h"
#include "machine/cpu.h"
#include "machine/apic.h"
#include "mm/mm.h"
#include "lib/atomic.h"
#include "lib/io.h"
#include "view/view.h"

extern GLOBAL_CPU *cpus;

extern uint32_t get_logic_cpu_id(void);
extern void schedule(void);
extern int init_hpet_timer(void);

static atomic_64_t ticks;
typedef struct timed_sleep {
    list_head_t item;
    wait_queue_t wait;
    uint64_t deadline;
    uint32_t refs; /* sleeper and timer can finish in either order */
} timed_sleep_t;

static spinlock_t sleep_lock;
static list_head_t sleepers;
#define LOAD_BALANCE_TICKS 64
extern atomic_64_t wall_clock_ticks;
extern uint64_t hpet_base;

void timer_intr_soft(void);
static inline uint32_t local_timer_timeout(CPU_ITEM *cpu);
static void add_timer(enum timer_type_enum timer_type,uint64_t first_ticks,uint32_t delta_ticks,pcb_t *task,uint32_t signal);
static void load_balance(uint32_t id);

void init_time(void)
{
    atomic_64_set(&ticks, 0);
    spin_lock_init(&sleep_lock);
    INIT_LIST_HEAD(&sleepers);
    if (!hpet_base){
        wb_printf("[ ERROR ] hpet not found!!\n");
        halt();
    }
    if (init_hpet_timer() < 0){
        wb_printf("[ ERROR ] hpet init failed!!\n");
        halt();
    }

    for (uint32_t i = 0; i < cpus->total_num; i++)
    {
        CPU_ITEM* cpu = &cpus->items[i];
        cpu->time_intr_reenter = 0;
        spin_list_init(&cpu->timer_list);
    }
    
    /* 设置AP核对中断的处理程序 */
    set_handler(2, (uint64_t)timer_intr_soft);
    enable_irq(2);
}

void timer_intr_soft(void){
    /* 进入时关着中断 */
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    set_EOI();
    cpu->io_preempt_used = 0;
    pcb_t *current = cpu->now_running;
    __atomic_fetch_add(&cpu->irq_timer_count, 1, __ATOMIC_RELAXED);
    if (current == cpu->idle)
        __atomic_fetch_add(&cpu->irq_idle_ticks, 1, __ATOMIC_RELAXED);
    if (current != cpu->idle)
        current->ticks--;
    if (cpu->time_intr_reenter){
        return;
    }
    cpu->time_intr_reenter++;
    int preempt_count = __atomic_load_n(&current->preempt_count, __ATOMIC_RELAXED);
    if (preempt_count > 0){
        cpu->time_intr_reenter--;
        return;
    }else if (preempt_count < 0 )
    {
        __atomic_store_n(&current->preempt_count, 0, __ATOMIC_RELAXED);
    }

    /* 调度请求标志 */
    bool need_schedule = true;
    if (id == 0)
        irq_event_dispatch(atomic_64_read(&ticks));
    /* step 1 处理本地时钟 */ 
    UNUSED uint32_t signal = local_timer_timeout(cpu);
    signal_wake_sleepers();
    if (id == 0) {
        list_head_t ready;
        INIT_LIST_HEAD(&ready);
        spin_lock(&sleep_lock);
        list_head_t *pos, *next;
        list_for_each_safe(pos, next, &sleepers) {
            timed_sleep_t *item = container_of(pos, timed_sleep_t, item);
            if (item->deadline <= atomic_64_read(&ticks)) {
                list_del_init(pos);
                list_add_tail(pos, &ready);
            }
        }
        spin_unlock(&sleep_lock);
        while (!list_empty(&ready)) {
            timed_sleep_t *item = container_of(ready.next, timed_sleep_t, item);
            list_del_init(&item->item);
            wake_up_all(&item->wait);
            if (__atomic_sub_fetch(&item->refs, 1, __ATOMIC_ACQ_REL) == 0)
                kfree(item);
        }
    }
    /* step 2 分析负载均衡 */
    if (cpus->total_num > 1 && ((atomic_64_read(&ticks) + id) % LOAD_BALANCE_TICKS) == 0){
        load_balance(id);
    }
    /* step 3 考虑是否需要调度 */
    if (current == cpu->idle) {
        /* An IRQ may have made a task ready while idle was halted. Do not
         * make it wait out idle's full quantum; retry next tick if busy. */
        need_schedule = false;
        if (spin_trylock(&cpu->ready_list.lock)) {
            need_schedule = !list_empty(&cpu->ready_list.list);
            spin_unlock(&cpu->ready_list.lock);
        }
    } else if (current->ticks > 0) {
        need_schedule = false;
    }
    cpu->time_intr_reenter--;
    if (need_schedule){
        current->ticks = DEFUALT_TICKS;
        if (current != cpu->idle){
            current->state = TASK_STATE_READY;
            spin_lock(&cpu->ready_list.lock);
            list_add_tail(&current->ready_list_item,&cpu->ready_list.list);
            cpu->total_ready_num++;
            __schedule_locked(0);
        }else{
            schedule();
        }
    }
    /* 判断信号递送 */

}

void timer_intr_soft_bsp(void){
    atomic_64_inc(&ticks);
    atomic_64_inc(&wall_clock_ticks);
    timer_intr_soft();
}

static void append_to_task_timer_list(spin_list_head_t *timer_list,timer_t *timer);
static void append_to_cpu_timer_list(spin_list_head_t *timer_list,timer_t *timer);

/**
 * @note 返回值的约定需要看include/lib/timer.h
 */
static inline uint32_t local_timer_timeout(CPU_ITEM *cpu){
    uint32_t flags = 0;
    list_head_t retired;
    INIT_LIST_HEAD(&retired);
    spin_lock(&cpu->ready_list.lock);
    spin_lock(&cpu->timer_list.lock);
    while (!list_empty(&cpu->timer_list.list))
    {
        list_head_t *next_list_item = cpu->timer_list.list.next;
        timer_t *timer = container_of(next_list_item,timer_t,list_item);
        if (timer->ticks > atomic_64_read(&ticks)){
            break;
        }
        list_del_init(next_list_item);
        if (timer->timer_type == TIMER_TASK_PERIODIC ||
            timer->timer_type == TIMER_TASK_SING)
            list_del_init(&timer->in_task_item);
        if (timer->timer_type == TIMER_TASK_PERIODIC){
            timer->task->signal |= timer->signal;
            timer->ticks += timer->delta_ticks;
            append_to_cpu_timer_list(&cpu->timer_list,timer);
            append_to_task_timer_list(&timer->task->timers,timer);
        }else if (timer->timer_type == TIMER_TASK_SING)
        {
            timer->task->signal |= timer->signal;
            list_add_tail(&timer->list_item, &retired);
        }else if (timer->timer_type == TIMER_SYS_SING)
        {
            flags |= timer->signal;
            list_add_tail(&timer->list_item, &retired);
        }else{
            flags |= timer->signal;
            timer->ticks += timer->delta_ticks;
            append_to_cpu_timer_list(&cpu->timer_list,timer);
        }
    }
    spin_unlock(&cpu->timer_list.lock);
    spin_unlock(&cpu->ready_list.lock);
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &retired) {
        list_del_init(pos);
        kfree(container_of(pos, timer_t, list_item));
    }
    return flags;
}

static void append_to_task_timer_list(spin_list_head_t *timer_list,timer_t *timer){
    list_head_t *target = timer_list->list.prev;
    list_head_t *pos;
    list_for_each(pos,&timer_list->list){
        timer_t *tmp = container_of(pos,timer_t,in_task_item);
        if (tmp->ticks > timer->ticks){
            target = tmp->in_task_item.prev;
            break;
        }
    }
    list_add(&timer->in_task_item,target);
}

static void append_to_cpu_timer_list(spin_list_head_t *timer_list,timer_t *timer){
    list_head_t *target = timer_list->list.prev;
    list_head_t *pos;
    list_for_each(pos,&timer_list->list){
        timer_t *tmp = container_of(pos,timer_t,list_item);
        if (tmp->ticks > timer->ticks){
            target = tmp->list_item.prev;
            break;
        }
    }
    list_add(&timer->list_item,target);
}

UNUSED static void add_timer(enum timer_type_enum timer_type,uint64_t first_ticks,uint32_t delta_ticks,pcb_t *task,uint32_t signal){
    if ((timer_type == TIMER_TASK_PERIODIC || timer_type == TIMER_TASK_SING) && !task)
        return;
    if ((timer_type == TIMER_TASK_PERIODIC || timer_type == TIMER_SYS_PERIODIC) &&
        !delta_ticks)
        return;
    timer_t *timer = kmalloc(sizeof(timer_t));
    INIT_LIST_HEAD(&timer->list_item);
    INIT_LIST_HEAD(&timer->in_task_item);
    timer->timer_type = timer_type;
    timer->ticks = first_ticks + atomic_64_read(&ticks);
    timer->delta_ticks = delta_ticks;
    timer->task = task;
    timer->signal = signal;
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    spin_lock(&cpu->ready_list.lock);
    spin_lock(&cpu->timer_list.lock);
    if (timer_type == TIMER_TASK_PERIODIC || timer_type == TIMER_TASK_SING)
        append_to_task_timer_list(&task->timers,timer);
    append_to_cpu_timer_list(&cpu->timer_list,timer);
    spin_unlock(&cpu->timer_list.lock);
    spin_unlock(&cpu->ready_list.lock);
    io_set_intr(intr);
}

/**
 * @brief 用于在CPU之间迁移ready进程
 * @note 这只是对于ready列表中的进程
 * @warning 必须要关中断执行,而且需要持有两个CPU的进程列表锁和定时器列表锁
 */
static void task_timer_travel(pcb_t *task,CPU_ITEM *from_cpu,CPU_ITEM *to_cpu,uint32_t to_id){
    spin_list_head_t *to_cpu_timer_list = &to_cpu->timer_list;
    list_head_t *pos;
    list_for_each(pos,&task->timers.list){
        timer_t *now_timer = container_of(pos,timer_t,in_task_item);
        list_del_init(&now_timer->list_item);
        append_to_cpu_timer_list(to_cpu_timer_list,now_timer);
    }
    task->cpuid = to_id;
    list_del_init(&task->ready_list_item);
    list_add_tail(&task->ready_list_item,&to_cpu->ready_list.list);
    from_cpu->total_ready_num--;
    to_cpu->total_ready_num++;
}

static inline void alloc_load_balance_lock(CPU_ITEM *cpu1,CPU_ITEM *cpu2){
    if ((uint64_t)cpu1 < (uint64_t)cpu2){
        spin_lock(&cpu1->ready_list.lock);
        spin_lock(&cpu1->timer_list.lock);
        spin_lock(&cpu2->ready_list.lock);
        spin_lock(&cpu2->timer_list.lock);
    }else{
        spin_lock(&cpu2->ready_list.lock);
        spin_lock(&cpu2->timer_list.lock);
        spin_lock(&cpu1->ready_list.lock);
        spin_lock(&cpu1->timer_list.lock);
    }
}

static inline void unlock_load_balance_lock(CPU_ITEM *cpu1,CPU_ITEM *cpu2){
    if ((uint64_t)cpu1 < (uint64_t)cpu2){
        spin_unlock(&cpu2->timer_list.lock);
        spin_unlock(&cpu2->ready_list.lock);
        spin_unlock(&cpu1->timer_list.lock);
        spin_unlock(&cpu1->ready_list.lock);
    }else{
        spin_unlock(&cpu1->timer_list.lock);
        spin_unlock(&cpu1->ready_list.lock);
        spin_unlock(&cpu2->timer_list.lock);
        spin_unlock(&cpu2->ready_list.lock);
    }
}

static void tasks_travel(uint32_t from_id,uint32_t to_id){
    if (from_id >= cpus->total_num || to_id >= cpus->total_num || from_id == to_id)
        return;
    CPU_ITEM *from_cpu = &cpus->items[from_id];
    CPU_ITEM *to_cpu = &cpus->items[to_id];
    alloc_load_balance_lock(from_cpu,to_cpu);
    uint32_t from_load = from_cpu->total_ready_num;
    uint32_t to_load = to_cpu->total_ready_num;
    if ((from_load <= to_load)|| (((from_load-to_load) >> 1) < MULTI_CORE_BALANCE_DELTA) ){
        /* 这里直接将粒度设为 MULTI_CORE_BALANCE_DELTA,认为差异小于它将没有迁移必要 */
        goto end;
    }
    list_head_t *cpu_task_list = &from_cpu->ready_list.list;
    for (uint32_t i = 0; i < MULTI_CORE_BALANCE_DELTA; i++)
    {
        pcb_t *task = container_of(cpu_task_list->prev,pcb_t,ready_list_item);
        task_timer_travel(task,from_cpu,to_cpu,to_id);
    }
end:
    unlock_load_balance_lock(from_cpu,to_cpu);
}

static void load_balance(uint32_t id){
    uint32_t busiest_cpu = -1;
    uint32_t max_load = 0;
    uint32_t min_load = UINT32_MAX;
    uint32_t min_cpu = -1;
    uint32_t now_load = 0;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        /* Sample one ready list at a time; tasks_travel rechecks both counts. */
        spin_lock(&cpu->ready_list.lock);
        uint32_t nr = cpu->total_ready_num;
        spin_unlock(&cpu->ready_list.lock);
        if (i == id)
            now_load = nr;
        if (nr > max_load) {
            max_load = nr;
            busiest_cpu = i;
        }
        if (nr < min_load) {
            min_load = nr;
            min_cpu = i;
        }
    }
    if (max_load - min_load < 2 * MULTI_CORE_BALANCE_DELTA){
        return;
    }
    if (now_load == max_load){
        tasks_travel(id,min_cpu);
    }else if (now_load == min_load){
        tasks_travel(busiest_cpu,id);
    }
}

uint64_t sys_time(void){
    return get_time();
}

typedef struct utimespec {
    uint64_t tv_sec;  // 秒
    uint64_t   tv_nsec; // 纳秒
} utimespec_t;

int sys_clock_gettime(void *addr){
    if (!user_buffer_accessible(get_current()->cr3, addr,
                                sizeof(utimespec_t), true))
        return OS_ERR_BAD_ADDRESS;
    utimespec_t time;
    uint64_t now = wall_time_ticks();
    time.tv_sec = now / CLOCK_FREQ;
    time.tv_nsec = (now % CLOCK_FREQ) * (1000000000UL / CLOCK_FREQ);
    return copy_to_user(addr,&time,sizeof(utimespec_t));
}

int sys_clock_getmonotonic(void *addr)
{
    if (!user_buffer_accessible(get_current()->cr3, addr,
                                sizeof(utimespec_t), true)) return OS_ERR_BAD_ADDRESS;
    uint64_t now = atomic_64_read(&ticks);
    utimespec_t time = {
        .tv_sec = now / CLOCK_FREQ,
        .tv_nsec = (now % CLOCK_FREQ) * (1000000000UL / CLOCK_FREQ),
    };
    return copy_to_user(addr, &time, sizeof(time));
}

int sys_clock_settime(const void *addr)
{
    if (!user_buffer_accessible(get_current()->cr3, addr,
                                sizeof(utimespec_t), false)) return OS_ERR_BAD_ADDRESS;
    utimespec_t requested = *(const utimespec_t *)addr;
    if (requested.tv_nsec >= 1000000000UL ||
        requested.tv_sec > UINT64_MAX / CLOCK_FREQ) return OS_ERR_INVALID;
    uint64_t desired = requested.tv_sec * CLOCK_FREQ +
                       requested.tv_nsec / (1000000000UL / CLOCK_FREQ);
    if (desired < requested.tv_sec * CLOCK_FREQ) return OS_ERR_INVALID;
    uint64_t raw = atomic_64_read(&wall_clock_ticks);
    atomic_64_set(&wall_clock_adjustment_ticks, desired - raw);
    return 0;
}

int sys_sleep_ms(uint32_t milliseconds)
{
    if (!milliseconds) return 0;
    timed_sleep_t *item = kmalloc(sizeof(*item));
    if (!item) return OS_ERR_NO_MEMORY;
    INIT_LIST_HEAD(&item->item);
    wait_queue_init(&item->wait);
    item->refs = 2;
    uint64_t delta = ((uint64_t)milliseconds * CLOCK_FREQ + 999) / 1000;
    item->deadline = atomic_64_read(&ticks) + delta;

    /* Hold the wait lock until the task is asleep. A timer firing between
     * publishing the timer record and sleeping must wait for that lock. */
    uint8_t intr = io_cli();
    spin_lock(&item->wait.lock);
    spin_lock(&sleep_lock);
    list_add_tail(&item->item, &sleepers);
    spin_unlock(&sleep_lock);
    bool interrupted = sleep_on_interruptible_locked(&item->wait);
    io_set_intr(intr);
    if (__atomic_sub_fetch(&item->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(item);
    return interrupted ? OS_ERR_INTERRUPTED : 0;
}

void mdelay(uint64_t ms){
    uint64_t start_ticks = atomic_64_read(&ticks);
    uint64_t delta = ms * CLOCK_FREQ / 1000;
    while (atomic_64_read(&ticks) - start_ticks < delta)
    {
        sys_yield();
    }
}
