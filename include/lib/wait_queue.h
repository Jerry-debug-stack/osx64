#ifndef OS_WAIT_QUEUE_H
#define OS_WAIT_QUEUE_H

#include "lib/safelist.h"

typedef struct wait_queue {
    spinlock_t lock;
    list_head_t list;   // 等待中的任务
} wait_queue_t;

typedef enum {
    WAIT_EVENT = 0,
    WAIT_TIMEOUT,
    WAIT_INTERRUPTED
} wait_result_t;

static inline void wait_queue_init(wait_queue_t *wq)
{
    spin_lock_init(&wq->lock);
    INIT_LIST_HEAD(&wq->list);
}

void init_wait_queue(wait_queue_t *wq);
void wait_test_init(void);
int sys_wait_test(uint64_t nanoseconds);
int sys_wait_test_wake(void);
void sleep_on_locked(wait_queue_t *wq);
/* Enter with wq->lock held. Returns true if a signal is pending. */
bool sleep_on_interruptible_locked(wait_queue_t *wq);
wait_result_t wait_on_timeout_locked(wait_queue_t *wq, uint64_t deadline_ns,
                                     bool interruptible);
void wake_up_all(wait_queue_t *wq);
void wake_up_all_io(wait_queue_t *wq);
void sleep_on(wait_queue_t *wq);
void wake_up_first(wait_queue_t *wq);

#endif
