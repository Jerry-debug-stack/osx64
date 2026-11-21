#include "lib/safelist.h"
#include "lib/io.h"
#include "task.h"
#include "machine/cpu.h"

/* ====================== 锁和调度安全点 ====================== */

extern GLOBAL_CPU *cpus;

void spin_lock_init(spinlock_t *lock)
{
    lock->lock = 0;
    lock->saved_flags = 0;
}

/* IRQ-safe spinlock.  The lock itself records the caller's IF so nested
 * irqsave-style locks restore the correct state. */
void spin_lock(spinlock_t *lock)
{
    uint64_t flags = io_cli();
    while (atomic_compare_exchange(&lock->lock, 0, 1) == 1)
        __asm__ __volatile__("pause");
    lock->saved_flags = flags;
    __sync_synchronize();
}

void spin_unlock(spinlock_t *lock)
{
    uint64_t flags = lock->saved_flags;
    __sync_synchronize();
    __sync_lock_release(&lock->lock);
    io_set_intr((uint8_t)(flags & 1));
}

int spin_trylock(spinlock_t *lock)
{
    uint64_t flags = io_cli();
    if (atomic_compare_exchange(&lock->lock, 0, 1) == 0) {
        lock->saved_flags = flags;
        __sync_synchronize();
        return 1;
    }
    io_set_intr((uint8_t)(flags & 1));
    return 0;
}

/* Preemption-only spinlock: interrupts remain enabled.  A timer IRQ may
 * interrupt the critical section and set CPU_ITEM.need_yield, but must not
 * schedule.  The outermost unlock consumes need_yield under cli. */
void spin_lock_preempt(spinlock_t *lock)
{
    pcb_t *current = get_current();
    __atomic_fetch_add(&current->preempt_num, 1, __ATOMIC_ACQ_REL);
    while (atomic_compare_exchange(&lock->lock, 0, 1) == 1)
        __asm__ __volatile__("pause");
    __sync_synchronize();
}

static void schedule_from_preempt_point(pcb_t *current, CPU_ITEM *cpu)
{
    if (current == cpu->idle) {
        schedule();
        return;
    }

    /* The interrupted task is still RUNNING.  It must be put on the ready
     * queue before the scheduler switches away from it; otherwise the task
     * remains RUNNING but is no longer reachable by any CPU. */
    spin_lock(&cpu->ready_list.lock);
    if (current->ready_list_item.next == &current->ready_list_item) {
        current->state = TASK_STATE_READY;
        list_add_tail(&current->ready_list_item, &cpu->ready_list.list);
        cpu->total_ready_num++;
    }
    __schedule_locked(0);
}

void spin_unlock_preempt(spinlock_t *lock)
{
    pcb_t *current = get_current();
    CPU_ITEM *cpu = &cpus->items[get_logic_cpu_id()];

    __sync_synchronize();
    __sync_lock_release(&lock->lock);

    uint8_t intr = io_cli();
    if (__atomic_sub_fetch(&current->preempt_num, 1, __ATOMIC_ACQ_REL) == 0 &&
        __atomic_exchange_n(&cpu->need_yield, 0, __ATOMIC_ACQ_REL)) {
        schedule_from_preempt_point(current, cpu);
    }
    io_set_intr(intr);
}

/* ====================== 互斥锁实现 ====================== */

/* 等待队列节点 */
typedef struct wait_queue_entry {
    pcb_t *task;  // 等待的任务
    list_head_t list;     // 链表节点
} wait_queue_entry_t;

/* 初始化互斥锁 */
void mutex_init(mutex_t *lock)
{
    lock->locked = 0;
    INIT_LIST_HEAD(&lock->wait_queue);
    spin_lock_init(&lock->queue_lock);
}

/* 获取互斥锁（可能睡眠） */
void mutex_lock(mutex_t *lock)
{
    uint8_t entry_intr = io_cli();
    for (;;) {
        spin_lock(&lock->queue_lock);
        if (__sync_bool_compare_and_swap(&lock->locked, 0, 1)) {
            spin_unlock(&lock->queue_lock);
            io_set_intr(entry_intr);
            return;
        }

        wait_queue_entry_t wait;
        wait.task = get_current();
        INIT_LIST_HEAD(&wait.list);
        list_add_tail(&wait.list, &lock->wait_queue);
        wait.task->state = TASK_STATE_SLEEP_NOT_INTR_ABLE;
        __schedule_other_locked(&lock->queue_lock);
        io_set_intr(entry_intr);

        // 正常唤醒时节点已摘除；意外唤醒时也不能留下栈上的等待节点。
        spin_lock(&lock->queue_lock);
        if (!list_empty(&wait.list))
            list_del_init(&wait.list);
        spin_unlock(&lock->queue_lock);
    }
}

/* 释放互斥锁 */
void mutex_unlock(mutex_t *lock)
{
    pcb_t *wake_task = NULL;
    spin_lock(&lock->queue_lock);
    __atomic_store_n(&lock->locked, 0, __ATOMIC_RELEASE);
    if (!list_empty(&lock->wait_queue)) {
        struct wait_queue_entry *wait = list_first_entry(&lock->wait_queue,
                                                         struct wait_queue_entry, list);
        wake_task = wait->task;
        list_del_init(&wait->list);
    }
    spin_unlock(&lock->queue_lock);
    /* The waiter may release the object containing this lock as soon as it runs. */
    if (wake_task)
        put_to_ready_list_first(wake_task);
}

/* 尝试获取互斥锁（非阻塞） */
int mutex_trylock(mutex_t *lock)
{
    spin_lock(&lock->queue_lock);
    int ret = __sync_bool_compare_and_swap(&lock->locked, 0, 1);
    spin_unlock(&lock->queue_lock);
    return ret;
}

/* ====================== 读写锁实现 ====================== */

/* 初始化读写锁 */
void rwlock_init(rwlock_t *lock)
{
    lock->readers = 0;
    lock->writer = 0;
    spin_lock_init(&lock->lock);
    INIT_LIST_HEAD(&lock->wait_queue);
}

/* Wait nodes live on the caller's stack until this call returns. Every node
 * is removed from the queue before its owner is allowed to return. */
typedef struct rw_waiter {
    list_head_t list;
    bool writer;
    bool granted;
} rw_waiter_t;

/* Called with lock->lock held and no active owner. Grant the FIFO head;
 * adjacent readers form one batch and may execute concurrently. */
static void rwlock_grant_next(rwlock_t *lock)
{
    if (lock->writer || lock->readers || list_empty(&lock->wait_queue))
        return;

    rw_waiter_t *first = list_first_entry(&lock->wait_queue, rw_waiter_t, list);
    if (first->writer) {
        list_del_init(&first->list);
        lock->writer = 1;
        first->granted = true;
        return;
    }

    while (!list_empty(&lock->wait_queue)) {
        rw_waiter_t *reader = list_first_entry(&lock->wait_queue, rw_waiter_t, list);
        if (reader->writer)
            break;
        list_del_init(&reader->list);
        lock->readers++;
        reader->granted = true;
    }
}

static void rwlock_wait(rwlock_t *lock, rw_waiter_t *waiter)
{
    for (;;) {
        spin_lock(&lock->lock);
        bool granted = waiter->granted;
        spin_unlock(&lock->lock);
        if (granted)
            return;
        sys_yield();
    }
}

/* 获取读锁 */
void read_lock(rwlock_t *lock)
{
    spin_lock(&lock->lock);
    if (!lock->writer && list_empty(&lock->wait_queue)) {
        lock->readers++;
        spin_unlock(&lock->lock);
        return;
    }
    rw_waiter_t waiter = {.writer = false, .granted = false};
    INIT_LIST_HEAD(&waiter.list);
    list_add_tail(&waiter.list, &lock->wait_queue);
    spin_unlock(&lock->lock);
    rwlock_wait(lock, &waiter);
}

/* 释放读锁 */
void read_unlock(rwlock_t *lock)
{
    spin_lock(&lock->lock);
    lock->readers--;
    if (lock->readers == 0)
        rwlock_grant_next(lock);
    spin_unlock(&lock->lock);
}

/* 获取写锁 */
void write_lock(rwlock_t *lock)
{
    spin_lock(&lock->lock);
    if (!lock->writer && lock->readers == 0 && list_empty(&lock->wait_queue)) {
        lock->writer = 1;
        spin_unlock(&lock->lock);
        return;
    }
    rw_waiter_t waiter = {.writer = true, .granted = false};
    INIT_LIST_HEAD(&waiter.list);
    list_add_tail(&waiter.list, &lock->wait_queue);
    spin_unlock(&lock->lock);
    rwlock_wait(lock, &waiter);
}

/* 释放写锁 */
void write_unlock(rwlock_t *lock)
{
    spin_lock(&lock->lock);
    lock->writer = 0;
    rwlock_grant_next(lock);
    spin_unlock(&lock->lock);
}
