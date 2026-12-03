#include <stdint.h>
#include "const.h"
#include "lib/wait_queue.h"
#include "task.h"
#include "lib/timer.h"
#include "view/view.h"
#include "machine/cpu.h"
#include "lib/io.h"

extern GLOBAL_CPU *cpus;

static wait_queue_t wait_test_wq;
static bool wait_test_ready;

extern task_manager_t task_manager;

void init_wait_queue(wait_queue_t *wq){
    spin_lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->list);
}

void wait_test_init(void)
{
    if (!wait_test_ready) {
        init_wait_queue(&wait_test_wq);
        wait_test_ready = true;
    }
}

int sys_wait_test(uint64_t nanoseconds)
{
    wait_test_init();
    uint64_t now_ns = hpet_time_ns();
    if (nanoseconds >= UINT64_MAX - now_ns)
        return OS_ERR_INVALID;
    spin_lock(&wait_test_wq.lock);
    wait_result_t result = wait_on_timeout_locked(&wait_test_wq,
                                                  now_ns + nanoseconds,
                                                  true);
    return (int)result;
}

int sys_wait_test_wake(void)
{
    wait_test_init();
    wake_up_all(&wait_test_wq);
    return 0;
}

void sleep_on(wait_queue_t *wq)
{
    uint32_t intr = io_cli();
    pcb_t *current = get_current();
    spin_lock(&wq->lock);
    list_add_tail(&current->wait_list_item, &wq->list);
    current->state = TASK_STATE_SLEEP_NOT_INTR_ABLE;
    __schedule_other_locked(&wq->lock);
    io_set_intr(intr);
}

void sleep_on_locked(wait_queue_t *wq)
{
    uint8_t intr = (uint8_t)(wq->lock.saved_flags & 1);
    pcb_t *current = get_current();
    list_add_tail(&current->wait_list_item, &wq->list);
    current->state = TASK_STATE_SLEEP_NOT_INTR_ABLE;
    __schedule_other_locked(&wq->lock);
    io_set_intr(intr);
}

bool sleep_on_interruptible_locked(wait_queue_t *wq)
{
    uint8_t intr = (uint8_t)(wq->lock.saved_flags & 1);
    pcb_t *current = get_current();
    spin_lock(&task_manager.all_list.lock);
    if (signal_pending_unblocked(current)) {
        spin_unlock(&task_manager.all_list.lock);
        spin_unlock(&wq->lock);
        io_set_intr(intr);
        return true;
    }
    current->interrupt_wait_queue = wq;
    spin_unlock(&task_manager.all_list.lock);
    list_add_tail(&current->wait_list_item, &wq->list);
    current->state = TASK_STATE_SLEEP_INTERRUPTABLE;
    __schedule_other_locked(&wq->lock);
    spin_lock(&task_manager.all_list.lock);
    current->interrupt_wait_queue = NULL;
    spin_unlock(&task_manager.all_list.lock);
    io_set_intr(intr);
    return signal_pending_unblocked(current);
}

wait_result_t wait_on_timeout_locked(wait_queue_t *wq, uint64_t deadline_ns,
                                     bool interruptible)
{
    pcb_t *current = get_current();
    wait_ctx_t *ctx = &current->io_wait;
    uint8_t intr = (uint8_t)(wq->lock.saved_flags & 1);
    uint32_t cpu_id = get_logic_cpu_id();
    CPU_ITEM *cpu = &cpus->items[cpu_id];

    /* A task has one io_wait context.  Sleeping while holding a
     * preemption-only lock would also make the scheduler handoff unsafe. */
    if (ctx->refs != 0 || !__atomic_load_n(&ctx->timer_done, __ATOMIC_ACQUIRE) ||
        current->preempt_num != 0)
        panic("wait_on_timeout pid=%d cpu=%u refs=%u done=%u preempt=%u wq=%p",
              current->pid, cpu_id, ctx->refs, ctx->timer_done,
              current->preempt_num, (void *)wq);

    if (deadline_ns <= hpet_time_ns()) {
        spin_unlock(&wq->lock);
        io_set_intr(intr);
        return WAIT_TIMEOUT;
    }

    if (interruptible) {
        spin_lock(&task_manager.all_list.lock);
        if (signal_pending_unblocked(current)) {
            spin_unlock(&task_manager.all_list.lock);
            spin_unlock(&wq->lock);
            io_set_intr(intr);
            return WAIT_INTERRUPTED;
        }
        current->interrupt_wait_queue = wq;
        spin_unlock(&task_manager.all_list.lock);
    }

    ctx->wait_queue = wq;
    ctx->refs = 2;
    ctx->timed_out = 0;
    ctx->timer_done = 0;
    INIT_LIST_HEAD(&ctx->expired_item);
    INIT_LIST_HEAD(&ctx->timer.list_item);
    INIT_LIST_HEAD(&ctx->timer.in_task_item);
    ctx->timer.deadline_ns = deadline_ns;
    ctx->timer.period_ns = 0;
    ctx->timer.timer_type = TIMER_WAIT;
    ctx->timer.task = current;
    ctx->timer.signal = 0;
    ctx->timer.owner_cpu = cpu_id;

    list_add_tail(&current->wait_list_item, &wq->list);
    current->state = interruptible ? TASK_STATE_SLEEP_INTERRUPTABLE :
                                    TASK_STATE_SLEEP_NOT_INTR_ABLE;

    spin_lock(&cpu->timer_list.lock);
    timer_list_insert(cpu, &ctx->timer);
    spin_unlock(&cpu->timer_list.lock);
    arm_tsc_timer(cpu);

    __schedule_other_locked(&wq->lock);

    if (interruptible) {
        spin_lock(&task_manager.all_list.lock);
        if (current->interrupt_wait_queue == wq)
            current->interrupt_wait_queue = NULL;
        spin_unlock(&task_manager.all_list.lock);
    }

    spin_lock(&cpu->timer_list.lock);
    bool queued = ctx->timer.list_item.next != &ctx->timer.list_item;
    if (queued) {
        list_del_init(&ctx->timer.list_item);
        __atomic_store_n(&ctx->timer_done, 1, __ATOMIC_RELEASE);
    }
    spin_unlock(&cpu->timer_list.lock);

    if (queued)
        (void)__atomic_sub_fetch(&ctx->refs, 1, __ATOMIC_ACQ_REL);

    while (!__atomic_load_n(&ctx->timer_done, __ATOMIC_ACQUIRE))
        __asm__ __volatile__("pause");
    (void)__atomic_sub_fetch(&ctx->refs, 1, __ATOMIC_ACQ_REL);

    wait_result_t result = WAIT_EVENT;
    if (interruptible && signal_pending_unblocked(current))
        result = WAIT_INTERRUPTED;
    else if (__atomic_load_n(&ctx->timed_out, __ATOMIC_ACQUIRE))
        result = WAIT_TIMEOUT;

    io_set_intr(intr);
    return result;
}

static void wake_up_all_kind(wait_queue_t *wq, bool io_completion)
{
    list_head_t pending;
    INIT_LIST_HEAD(&pending);
    spin_lock(&wq->lock);
    list_splice_init(&wq->list, &pending);
    /* A signal IRQ may inspect this task after we release wq->lock but
     * before we publish it on a ready list. Claim every waiter now so it
     * cannot be selected for a second wakeup in that interval. */
    list_head_t *item;
    list_for_each(item, &pending) {
        pcb_t *task = container_of(item, pcb_t, wait_list_item);
        task->state = TASK_STATE_READY;
    }
    spin_unlock(&wq->lock);
    // 发布可运行任务后，它可能立刻释放自己的等待队列。
    while (!list_empty(&pending)) {
        list_head_t *pos = pending.next;
        list_del_init(pos);
        pcb_t *task = container_of(pos, pcb_t, wait_list_item);
        if (io_completion)
            put_to_ready_list_first_io(task);
        else
            put_to_ready_list_first(task);
    }
}

void wake_up_all(wait_queue_t *wq)
{
    wake_up_all_kind(wq, false);
}

void wake_up_all_io(wait_queue_t *wq)
{
    wake_up_all_kind(wq, true);
}

void wake_up_first(wait_queue_t *wq){
    pcb_t *task = NULL;
    spin_lock(&wq->lock);
    if (!list_empty(&wq->list)){
        list_head_t *pos = wq->list.next;
        list_del_init(pos);
        task = container_of(pos, pcb_t, wait_list_item);
        /* Claim it before the signal IRQ can observe the released lock. */
        task->state = TASK_STATE_READY;
    }
    spin_unlock(&wq->lock);
    if (task)
        put_to_ready_list_first(task);
}

