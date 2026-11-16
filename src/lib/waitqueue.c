#include <stdint.h>
#include "const.h"
#include "lib/wait_queue.h"
#include "task.h"
#include "lib/io.h"

void init_wait_queue(wait_queue_t *wq){
    spin_lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->list);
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
    uint32_t intr = io_cli();
    pcb_t *current = get_current();
    list_add_tail(&current->wait_list_item, &wq->list);
    current->state = TASK_STATE_SLEEP_NOT_INTR_ABLE;
    __schedule_other_locked(&wq->lock);
    io_set_intr(intr);
}

static void wake_up_all_kind(wait_queue_t *wq, bool io_completion)
{
    list_head_t pending;
    INIT_LIST_HEAD(&pending);
    spin_lock(&wq->lock);
    list_splice_init(&wq->list, &pending);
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
    }
    spin_unlock(&wq->lock);
    if (task)
        put_to_ready_list_first(task);
}

