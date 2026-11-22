#include <stdint.h>
#include "const.h"
#include "uconst.h"
#include "lib/timer.h"
#include "lib/wait_queue.h"
#include "lib/irq_event.h"
#include "machine/cpu.h"
#include "machine/apic.h"
#include "machine/msr.h"
#include "mm/mm.h"
#include "lib/atomic.h"
#include "lib/io.h"
#include "lib/string.h"
#include "view/view.h"

extern GLOBAL_CPU *cpus;

extern uint32_t get_logic_cpu_id(void);
extern void schedule(void);
extern int init_hpet_timer(void);
extern int init_hpet_periodic(void);

typedef struct timed_sleep {
    timer_t timer;
    list_head_t expired_item;
    wait_queue_t wait;
    uint32_t refs; /* sleeper and timer can finish in either order */
} timed_sleep_t;

extern uint64_t hpet_base;

static int cpuid_has_tsc_deadline(void)
{
    uint64_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    return (c & (1ULL << 24)) != 0;
}

static int cpuid_has_invariant_tsc(void)
{
    uint64_t a, b, c, d;
    cpuid(0x80000000, &a, &b, &c, &d);
    if (a < 0x80000007)
        return 0;
    cpuid(0x80000007, &a, &b, &c, &d);
    return (d & (1ULL << 8)) != 0;
}

void calibrate_cpu_tsc(uint32_t id)
{
    CPU_ITEM *cpu = &cpus->items[id];
    cpu->has_tsc_deadline = cpuid_has_tsc_deadline();
    cpu->has_invariant_tsc = cpuid_has_invariant_tsc();

    uint8_t intr = io_cli();
    uint64_t t0_hpet = hpet_counter_now();
    uint64_t t0_tsc = rdtsc();
    hpet_udelay(50000);
    uint64_t t1_tsc = rdtsc();
    uint64_t t1_hpet = hpet_counter_now();
    io_set_intr(intr);

    uint64_t dtsc = t1_tsc - t0_tsc;
    uint64_t dhpet = t1_hpet - t0_hpet;
    uint64_t hfreq = hpet_counter_frequency_hz();
    if (!dtsc || !dhpet || !hfreq)
        halt();
    cpu->tsc_hz = (dtsc * hfreq) / dhpet;
    if (!cpu->tsc_hz)
        halt();
}

/* Idle/load-balance safety wake.  This is deliberately much longer than a
 * scheduler slice: real one-shot timers arm themselves earlier. */
#define MAINTENANCE_NS (100ULL * 1000 * 1000)
static timer_t maintenance_timers[MAX_CPU_NUM];

void timer_list_insert(CPU_ITEM *cpu, timer_t *timer)
{
    list_head_t *target = cpu->timer_list.list.prev;
    list_head_t *pos;
    list_for_each(pos, &cpu->timer_list.list) {
        timer_t *tmp = container_of(pos, timer_t, list_item);
        if (tmp->deadline_ns > timer->deadline_ns) {
            target = tmp->list_item.prev;
            break;
        }
    }
    list_add(&timer->list_item, target);
}

void arm_tsc_timer(CPU_ITEM *cpu)
{
    if (!cpu->tsc_hz || !cpu->has_tsc_deadline)
        return;

    /* The list snapshot, MSR write, and armed_deadline_ns publication are one
     * local-CPU transaction.  A timer IRQ between the MSR write and the field
     * update would otherwise let the handler re-arm from stale state. */
    uint8_t intr = io_cli();
    uint64_t deadline_ns = UINT64_MAX;
    spin_lock(&cpu->timer_list.lock);
    if (!list_empty(&cpu->timer_list.list)) {
        timer_t *timer = container_of(cpu->timer_list.list.next,
                                      timer_t, list_item);
        deadline_ns = timer->deadline_ns;
    }
    spin_unlock(&cpu->timer_list.lock);

    if (deadline_ns == UINT64_MAX) {
        msr_write(IA32_TSC_DEADLINE, 0);
        cpu->armed_deadline_ns = 0;
        io_set_intr(intr);
        return;
    }

    uint64_t now_ns = hpet_time_ns();
    /* Some platforms deliver TSC-deadline interrupts slightly before the
     * programmed value.  Arming a deadline already in the past (or within
     * 100us) would then produce a tight interrupt/rearm loop.  Delay such a
     * wake by at most 100us; timer expiry remains otherwise unchanged. */
    if (deadline_ns < now_ns + 100000ULL)
        deadline_ns = now_ns + 100000ULL;
    uint64_t delta_ns = deadline_ns > now_ns ? deadline_ns - now_ns : 1;
    /* Do not multiply delta_ns * tsc_hz directly: a multi-second deadline
     * at ~3 GHz overflows before the division and can arm in the past. */
    uint64_t whole_s = delta_ns / 1000000000ULL;
    uint64_t frac_ns = delta_ns % 1000000000ULL;
    uint64_t ticks;
    if (whole_s > UINT64_MAX / cpu->tsc_hz) {
        ticks = UINT64_MAX;
    } else {
        ticks = whole_s * cpu->tsc_hz;
        uint64_t frac_ticks =
            (frac_ns * cpu->tsc_hz + 999999999ULL) / 1000000000ULL;
        if (ticks > UINT64_MAX - frac_ticks)
            ticks = UINT64_MAX;
        else
            ticks += frac_ticks;
    }
    if (!ticks)
        ticks = 1;
    uint64_t now_tsc = rdtsc();
    uint64_t deadline_tsc = now_tsc + ticks;
    if (deadline_tsc < now_tsc)
        deadline_tsc = UINT64_MAX;
    msr_write(IA32_TSC_DEADLINE, deadline_tsc);
    cpu->armed_deadline_ns = deadline_ns;
    io_set_intr(intr);
}

void init_tsc_timer(uint32_t id)
{
    CPU_ITEM *cpu = &cpus->items[id];
    if (!cpu->has_tsc_deadline) {
        wb_printf("[ FATAL ] CPU%u lacks TSC-deadline; unsupported timer platform\n",
                  id);
        halt();
    }
    volatile uint32_t *lapic = cpu->local_apic;
    if (!lapic) {
        wb_printf("[FATAL] CPU%u has no local APIC\n", id);
        halt();
    }
    msr_write(IA32_TSC_DEADLINE, 0);
    lapic[LVTTimer] = LVT_MASKED | TIMER_TSC_DEADLINE |
                      INTERRUPT_VECTOR_TIMER;
    /* LVT write above unmasks the timer; it stays dormant until the first
     * arm_tsc_timer() after the CPU enters its scheduler. */
    lapic[LVTTimer] &= ~LVT_MASKED;
}

uint64_t wall_time_ns(void)
{
    uint64_t mono = hpet_time_ns();
    int64_t offset = (int64_t)atomic_64_read(&wall_clock_offset_ns);
    if (offset >= 0)
        return mono + (uint64_t)offset;
    uint64_t magnitude = (uint64_t)(-(offset + 1)) + 1;
    return mono >= magnitude ? mono - magnitude : 0;
}

void timer_intr_soft(void);
static inline uint32_t local_timer_timeout(CPU_ITEM *cpu, uint64_t now_ns,
                                            list_head_t *expired_sleeps,
                                            list_head_t *expired_waits);
static void add_timer(enum timer_type_enum timer_type,uint64_t first_ns,
                      uint64_t period_ns,pcb_t *task,uint32_t signal);
static bool load_balance(uint32_t id);

void init_time(void)
{
    if (!hpet_base){
        wb_printf("[ ERROR ] hpet not found!!\n");
        halt();
    }
    if (init_hpet_timer() < 0){
        wb_printf("[ ERROR ] hpet init failed!!\n");
        halt();
    }
    calibrate_cpu_tsc(0);
    wb_printf("[ TSC  ] CPU0 deadline=%u invariant=%u hz=%lu\n",
              cpus->items[0].has_tsc_deadline,
              cpus->items[0].has_invariant_tsc,
              cpus->items[0].tsc_hz);
    if (!cpus->items[0].has_tsc_deadline) {
        wb_printf("[ FATAL ] CPU0 lacks TSC-deadline; unsupported timer platform\n");
        halt();
    }
    init_tsc_timer(0);

    for (uint32_t i = 0; i < cpus->total_num; i++)
    {
        CPU_ITEM* cpu = &cpus->items[i];
        cpu->last_load_balance_ns = 0;
        spin_list_init(&cpu->timer_list);
        cpu->sched_expired = 0;
    }
    
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        timer_t *maint = &maintenance_timers[i];
        maint->deadline_ns = hpet_time_ns() + MAINTENANCE_NS;
        maint->period_ns = MAINTENANCE_NS;
        maint->timer_type = TIMER_MAINTENANCE;
        maint->task = NULL;
        maint->signal = 0;
        maint->owner_cpu = i;
        INIT_LIST_HEAD(&maint->list_item);
        INIT_LIST_HEAD(&maint->in_task_item);
        spin_lock(&cpus->items[i].timer_list.lock);
        timer_list_insert(&cpus->items[i], maint);
        spin_unlock(&cpus->items[i].timer_list.lock);
    }

    /* The timer vector is driven by per-CPU TSC-deadline LVT timers. */
    set_handler(2, (uint64_t)timer_intr_soft);
}

void timer_intr_soft(void){
    /* Interrupts are disabled by the IDT gate. */
    uint32_t id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[id];
    uint64_t now_ns = hpet_time_ns();
    set_EOI();
    if (cpu->debug_core)
        return;
    bool lazy_wake = false;
    if (cpu->armed_deadline_ns && now_ns < cpu->armed_deadline_ns)
        __atomic_fetch_add(&cpu->timer_early_count, 1, __ATOMIC_RELAXED);
    spin_lock(&cpu->timer_list.lock);
    if (cpu->armed_deadline_ns && now_ns >= cpu->armed_deadline_ns) {
        lazy_wake = list_empty(&cpu->timer_list.list);
        if (!lazy_wake) {
            timer_t *head = container_of(cpu->timer_list.list.next,
                                         timer_t, list_item);
            lazy_wake = head->deadline_ns > now_ns;
        }
    }
    spin_unlock(&cpu->timer_list.lock);
    if (lazy_wake)
        cpu->lazy_rearm_count++;
    arm_tsc_timer(cpu);
    cpu->io_preempt_used = 0;
    pcb_t *current = cpu->now_running;
    __atomic_fetch_add(&cpu->irq_timer_count, 1, __ATOMIC_RELAXED);
    if (current == cpu->idle)
        __atomic_fetch_add(&cpu->irq_idle_ticks, 1, __ATOMIC_RELAXED);
    uint32_t preempt_num = __atomic_load_n(&current->preempt_num, __ATOMIC_RELAXED);

    list_head_t expired_sleeps;
    list_head_t expired_waits;
    INIT_LIST_HEAD(&expired_sleeps);
    INIT_LIST_HEAD(&expired_waits);
    UNUSED uint32_t signal = local_timer_timeout(cpu, now_ns,
                                                 &expired_sleeps,
                                                 &expired_waits);
    signal_wake_sleepers();
    bool sleeper_woke = false;
    while (!list_empty(&expired_sleeps)) {
        list_head_t *pos = expired_sleeps.next;
        timed_sleep_t *item = container_of(pos, timed_sleep_t,
                                           expired_item);
        list_del_init(pos);
        wake_up_all(&item->wait);
        sleeper_woke = true;
        if (__atomic_sub_fetch(&item->refs, 1, __ATOMIC_ACQ_REL) == 0)
            kfree(item);
    }
    while (!list_empty(&expired_waits)) {
        list_head_t *pos = expired_waits.next;
        wait_ctx_t *ctx = container_of(pos, wait_ctx_t, expired_item);
        list_del_init(pos);
        __atomic_store_n(&ctx->timed_out, 1, __ATOMIC_RELEASE);
        pcb_t *task = ctx->timer.task;
        wait_queue_t *wq = ctx->wq;
        bool woke = false;
        spin_lock(&wq->lock);
        if (task->wait_list_item.next != &task->wait_list_item) {
            list_del_init(&task->wait_list_item);
            task->state = TASK_STATE_READY;
            woke = true;
        }
        spin_unlock(&wq->lock);
        if (woke)
            put_to_ready_list_first(task);
        (void)__atomic_sub_fetch(&ctx->refs, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&ctx->timer_done, 1, __ATOMIC_RELEASE);
    }
    bool pulled = false;
    if (now_ns - cpu->last_load_balance_ns >= LOAD_BALANCE_NS) {
        cpu->last_load_balance_ns = now_ns;
        pulled = load_balance(id);
    }
    bool need_schedule = true;
    if (current == cpu->idle) {
        need_schedule = false;
        if (spin_trylock(&cpu->ready_list.lock)) {
            need_schedule = !list_empty(&cpu->ready_list.list);
            spin_unlock(&cpu->ready_list.lock);
        }
    } else {
        need_schedule = cpu->sched_expired != 0 || sleeper_woke || pulled;
        cpu->sched_expired = 0;
    }
    if (preempt_num > 0) {
        if (need_schedule)
            cpu->need_yield = 1;
        arm_tsc_timer(cpu);
        return;
    }
    if (need_schedule){
        if (current != cpu->idle){
            current->state = TASK_STATE_READY;
            spin_lock(&cpu->ready_list.lock);
            if (current->ready_list_item.next == &current->ready_list_item) {
                list_add_tail(&current->ready_list_item,&cpu->ready_list.list);
                cpu->total_ready_num++;
            }
            __schedule_locked(0);
        }else{
            schedule();
        }
    }
    arm_tsc_timer(cpu);
}

static void append_to_task_timer_list(spin_list_head_t *timer_list,timer_t *timer);
static void append_to_cpu_timer_list(spin_list_head_t *timer_list,timer_t *timer);

/**
 * @note 返回值的约定需要看include/lib/timer.h
 */
static inline uint32_t local_timer_timeout(CPU_ITEM *cpu, uint64_t now_ns,
                                            list_head_t *expired_sleeps,
                                            list_head_t *expired_waits){
    uint32_t flags = 0;
    list_head_t retired;
    INIT_LIST_HEAD(&retired);
    spin_lock(&cpu->ready_list.lock);
    spin_lock(&cpu->timer_list.lock);
    while (!list_empty(&cpu->timer_list.list))
    {
        list_head_t *next_list_item = cpu->timer_list.list.next;
        timer_t *timer = container_of(next_list_item,timer_t,list_item);
        if (timer->deadline_ns > now_ns){
            break;
        }
        list_del_init(next_list_item);
        if ((unsigned)timer->timer_type < 8)
            __atomic_fetch_add(&cpu->timer_type_count[timer->timer_type], 1,
                               __ATOMIC_RELAXED);
        if (timer->timer_type == TIMER_TASK_PERIODIC ||
            timer->timer_type == TIMER_TASK_SING)
            list_del_init(&timer->in_task_item);
        if (timer->timer_type == TIMER_TASK_SCHED) {
            timer->task->sched_timer_queued = false;
            timer->task->slice_remaining_ns = SCHED_QUANTUM_NS;
            cpu->sched_expired = 1;
        } else if (timer->timer_type == TIMER_WAIT) {
            wait_ctx_t *ctx = container_of(timer, wait_ctx_t, timer);
            list_add_tail(&ctx->expired_item, expired_waits);
        } else if (timer->timer_type == TIMER_SLEEP) {
            timed_sleep_t *item = container_of(timer, timed_sleep_t, timer);
            list_add_tail(&item->expired_item, expired_sleeps);
        } else if (timer->timer_type == TIMER_MAINTENANCE) {
            timer->deadline_ns += timer->period_ns;
            timer_list_insert(cpu, timer);
        } else if (timer->timer_type == TIMER_TASK_PERIODIC){
            timer->task->signal |= timer->signal;
            timer->deadline_ns += timer->period_ns;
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
            timer->deadline_ns += timer->period_ns;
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
        if (tmp->deadline_ns > timer->deadline_ns){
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
        if (tmp->deadline_ns > timer->deadline_ns){
            target = tmp->list_item.prev;
            break;
        }
    }
    list_add(&timer->list_item,target);
}

UNUSED static void add_timer(enum timer_type_enum timer_type,uint64_t first_ns,uint64_t period_ns,pcb_t *task,uint32_t signal){
    if ((timer_type == TIMER_TASK_PERIODIC || timer_type == TIMER_TASK_SING) && !task)
        return;
    if ((timer_type == TIMER_TASK_PERIODIC || timer_type == TIMER_SYS_PERIODIC) &&
        !period_ns)
        return;
    timer_t *timer = kmalloc(sizeof(timer_t));
    if (!timer)
        return;
    INIT_LIST_HEAD(&timer->list_item);
    INIT_LIST_HEAD(&timer->in_task_item);
    timer->timer_type = timer_type;
    timer->deadline_ns = hpet_time_ns() + first_ns;
    timer->period_ns = period_ns;
    timer->task = task;
    timer->signal = signal;
    uint8_t intr = io_cli();
    uint32_t id = get_logic_cpu_id();
    timer->owner_cpu = id;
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

int timer_arm_task(uint64_t nanoseconds, uint32_t signal)
{
    if (!nanoseconds)
        return OS_ERR_INVALID;
    uint64_t now_ns = hpet_time_ns();
    if (nanoseconds >= UINT64_MAX - now_ns)
        return OS_ERR_INVALID;
    timer_t *timer = kmalloc(sizeof(*timer));
    if (!timer)
        return OS_ERR_NO_MEMORY;
    INIT_LIST_HEAD(&timer->list_item);
    INIT_LIST_HEAD(&timer->in_task_item);
    timer->deadline_ns = now_ns + nanoseconds;
    timer->period_ns = 0;
    timer->timer_type = TIMER_TASK_SING;
    timer->task = get_current();
    timer->signal = signal;
    timer->owner_cpu = get_logic_cpu_id();

    CPU_ITEM *cpu = &cpus->items[timer->owner_cpu];
    spin_lock(&cpu->timer_list.lock);
    append_to_task_timer_list(&timer->task->timers, timer);
    timer_list_insert(cpu, timer);
    spin_unlock(&cpu->timer_list.lock);
    arm_tsc_timer(cpu);
    return 0;
}

int sys_timer_test(uint64_t nanoseconds, uint32_t signal)
{
    return timer_arm_task(nanoseconds, signal);
}

int sys_timer_lazy_test(uint64_t nanoseconds)
{
    if (!nanoseconds)
        return OS_ERR_INVALID;
    uint64_t now_ns = hpet_time_ns();
    if (nanoseconds >= UINT64_MAX - now_ns)
        return OS_ERR_INVALID;
    timer_t *timer = kmalloc(sizeof(*timer));
    if (!timer)
        return OS_ERR_NO_MEMORY;
    INIT_LIST_HEAD(&timer->list_item);
    INIT_LIST_HEAD(&timer->in_task_item);
    timer->deadline_ns = now_ns + nanoseconds;
    timer->period_ns = 0;
    timer->timer_type = TIMER_TASK_SING;
    timer->task = get_current();
    timer->signal = 0;
    timer->owner_cpu = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[timer->owner_cpu];
    spin_lock(&cpu->timer_list.lock);
    append_to_task_timer_list(&timer->task->timers, timer);
    timer_list_insert(cpu, timer);
    spin_unlock(&cpu->timer_list.lock);
    arm_tsc_timer(cpu);

    /* Remove without re-arming the source.  The old TSC deadline remains and
     * must produce exactly one lazy wake, then re-arm to the next event. */
    spin_lock(&cpu->timer_list.lock);
    list_del_init(&timer->list_item);
    list_del_init(&timer->in_task_item);
    spin_unlock(&cpu->timer_list.lock);
    kfree(timer);
    return 0;
}

/**
 * @brief 用于在CPU之间迁移ready进程
 * @note 这只是对于ready列表中的进程
 * @warning 必须要关中断执行,而且需要持有两个CPU的进程列表锁和定时器列表锁
 */
static bool task_timer_travel(pcb_t *task, CPU_ITEM *from_cpu, CPU_ITEM *to_cpu)
{
    if (!task || task == from_cpu->idle || task->sched_timer_queued ||
        task->state != TASK_STATE_READY)
        return false;

    /* Only task-associated signal timers move with a ready task.  The
     * scheduler timer belongs to the running CPU and a sleep timer belongs
     * to a sleeping task; neither is present on a ready task. */
    list_head_t *pos;
    list_for_each(pos, &task->timers.list) {
        timer_t *timer = container_of(pos, timer_t, in_task_item);
        if (timer->timer_type != TIMER_TASK_SING &&
            timer->timer_type != TIMER_TASK_PERIODIC)
            continue;
        list_del_init(&timer->list_item);
        timer->owner_cpu = to_cpu->logic_id;
        timer_list_insert(to_cpu, timer);
        to_cpu->timer_migrate_count++;
    }
    task->cpuid = to_cpu->logic_id;
    list_del_init(&task->ready_list_item);
    list_add_tail(&task->ready_list_item, &to_cpu->ready_list.list);
    if (from_cpu->total_ready_num)
        from_cpu->total_ready_num--;
    to_cpu->total_ready_num++;
    return true;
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

static bool load_balance(uint32_t id)
{
    if (id >= cpus->total_num || cpus->items[id].debug_core)
        return false;

    CPU_ITEM *local = &cpus->items[id];
    uint32_t local_load;
    spin_lock(&local->ready_list.lock);
    local_load = local->total_ready_num;
    spin_unlock(&local->ready_list.lock);

    uint32_t busiest = UINT32_MAX;
    uint32_t max_load = 0;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        CPU_ITEM *cpu = &cpus->items[i];
        if (cpu->debug_core || i == id)
            continue;
        spin_lock(&cpu->ready_list.lock);
        uint32_t load = cpu->total_ready_num;
        spin_unlock(&cpu->ready_list.lock);
        if (load > max_load) {
            max_load = load;
            busiest = i;
        }
    }
    if (busiest == UINT32_MAX ||
        max_load < local_load + 2 * MULTI_CORE_BALANCE_DELTA)
        return false;

    CPU_ITEM *source = &cpus->items[busiest];
    alloc_load_balance_lock(local, source);

    uint32_t moved = 0;
    /* Recheck under both locks: another pull may have changed either side.
     * Move half the excess in one trigger so a burst does not need one
     * load-balance tick per task.  The batch cap bounds lock hold time. */
    if (source->total_ready_num >= local->total_ready_num +
                                2 * MULTI_CORE_BALANCE_DELTA) {
        uint32_t excess = source->total_ready_num - local->total_ready_num;
        uint32_t target = (excess + 1) / 2;
        if (target > MULTI_CORE_BALANCE_BATCH)
            target = MULTI_CORE_BALANCE_BATCH;
        while (moved < target &&
               source->total_ready_num > local->total_ready_num) {
            list_head_t *head = &source->ready_list.list;
            list_head_t *pos = head->prev;
            bool progress = false;
            while (pos != head) {
                pcb_t *task = container_of(pos, pcb_t, ready_list_item);
                list_head_t *prev = pos->prev;
                if (task_timer_travel(task, source, local)) {
                    moved++;
                    progress = true;
                    break;
                }
                pos = prev;
            }
            if (!progress)
                break;
        }
    }
    unlock_load_balance_lock(local, source);
    if (moved) {
        local->load_pull_count++;
        local->load_pull_tasks += moved;
        /* Destination is the current CPU and owns the new list entries.
         * Source is intentionally not re-armed; it may take one lazy wake. */
        arm_tsc_timer(local);
    }
    return moved != 0;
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
    uint64_t now = wall_time_ns();
    time.tv_sec = now / 1000000000ULL;
    time.tv_nsec = now % 1000000000ULL;
    return copy_to_user(addr,&time,sizeof(utimespec_t));
}

int sys_clock_getmonotonic(void *addr)
{
    if (!user_buffer_accessible(get_current()->cr3, addr,
                                sizeof(utimespec_t), true)) return OS_ERR_BAD_ADDRESS;
    uint64_t now = hpet_time_ns();
    utimespec_t time = {
        .tv_sec = now / 1000000000ULL,
        .tv_nsec = now % 1000000000ULL,
    };
    return copy_to_user(addr, &time, sizeof(time));
}

int sys_clock_settime(const void *addr)
{
    if (!user_buffer_accessible(get_current()->cr3, addr,
                                sizeof(utimespec_t), false)) return OS_ERR_BAD_ADDRESS;
    utimespec_t requested = *(const utimespec_t *)addr;
    if (requested.tv_nsec >= 1000000000ULL ||
        requested.tv_sec > (uint64_t)INT64_MAX / 1000000000ULL)
        return OS_ERR_INVALID;
    uint64_t desired = requested.tv_sec * 1000000000ULL + requested.tv_nsec;
    uint64_t now = hpet_time_ns();
    if (desired > now + (uint64_t)INT64_MAX ||
        now > desired + (uint64_t)INT64_MAX)
        return OS_ERR_INVALID;
    atomic_64_set(&wall_clock_offset_ns,
                  (uint64_t)((int64_t)(desired - now)));
    return 0;
}

int sys_sleep_ns(uint64_t nanoseconds)
{
    if (!nanoseconds) return 0;
    uint64_t now_ns = hpet_time_ns();
    if (nanoseconds >= UINT64_MAX - now_ns) return OS_ERR_INVALID;
    timed_sleep_t *item = kmalloc(sizeof(*item));
    if (!item) return OS_ERR_NO_MEMORY;
    wait_queue_init(&item->wait);
    INIT_LIST_HEAD(&item->expired_item);
    item->refs = 2;
    item->timer.deadline_ns = now_ns + nanoseconds;
    item->timer.period_ns = 0;
    item->timer.timer_type = TIMER_SLEEP;
    /* Diagnostic ownership only; TIMER_SLEEP expiry ignores task. */
    item->timer.task = get_current();
    item->timer.signal = 0;
    INIT_LIST_HEAD(&item->timer.list_item);
    INIT_LIST_HEAD(&item->timer.in_task_item);

    /* Hold the wait lock until the task is asleep. A timer firing between
     * publishing the timer record and sleeping must wait for that lock. */
    uint8_t intr = io_cli();
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];
    item->timer.owner_cpu = cpu->logic_id;
    spin_lock(&item->wait.lock);
    spin_lock(&cpu->timer_list.lock);
    timer_list_insert(cpu, &item->timer);
    spin_unlock(&cpu->timer_list.lock);
    arm_tsc_timer(cpu);
    bool interrupted = sleep_on_interruptible_locked(&item->wait);

    spin_lock(&cpu->timer_list.lock);
    bool queued = item->timer.list_item.next != &item->timer.list_item;
    if (queued)
        list_del_init(&item->timer.list_item);
    spin_unlock(&cpu->timer_list.lock);
    if (queued) {
        arm_tsc_timer(cpu);
        (void)__atomic_sub_fetch(&item->refs, 1, __ATOMIC_ACQ_REL);
    }
    io_set_intr(intr);
    if (__atomic_sub_fetch(&item->refs, 1, __ATOMIC_ACQ_REL) == 0)
        kfree(item);
    return interrupted ? OS_ERR_INTERRUPTED : 0;
}

int sys_sleep_ms(uint32_t milliseconds)
{
    return sys_sleep_ns((uint64_t)milliseconds * 1000000ULL);
}

void mdelay(uint64_t ms){
    hpet_udelay(ms * 1000ULL);
}
