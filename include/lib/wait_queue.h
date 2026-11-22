#ifndef OS_WAIT_QUEUE_H
#define OS_WAIT_QUEUE_H

#include "lib/safelist.h"

typedef struct wait_queue {
    spinlock_t lock;
    list_head_t list;   // 等待中的任务
} wait_queue_t;

static inline void wait_queue_init(wait_queue_t *wq)
{
    spin_lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->list);
}

void init_wait_queue(wait_queue_t *wq);
void sleep_on_locked(wait_queue_t *wq);
/* Enter with wq->lock held. Returns true if a signal is pending. */
bool sleep_on_interruptible_locked(wait_queue_t *wq);
void wake_up_all(wait_queue_t *wq);
void wake_up_all_io(wait_queue_t *wq);
void sleep_on(wait_queue_t *wq);
void wake_up_first(wait_queue_t *wq);

#endif
