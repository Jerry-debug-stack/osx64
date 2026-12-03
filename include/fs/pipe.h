#ifndef OS_PIPE_H
#define OS_PIPE_H

#include <stdint.h>
#include "lib/wait_queue.h"

#define PIPE_BUFSIZE (4096 * 4)

typedef struct pipe {
    /* Endpoints and the generations used to observe open/close changes. */
    uint32_t readers;
    uint32_t writers;
    uint32_t reader_generation;
    uint32_t writer_generation;
    bool named;

    /* Ring buffer and write serialization. */
    spinlock_t lock;
    mutex_t write_lock;
    uint32_t buf_head;
    uint32_t buf_tail;
    char buf[PIPE_BUFSIZE];

    /* Separate waits for data, capacity and FIFO open. */
    wait_queue_t read_wq;
    wait_queue_t write_wq;
    wait_queue_t open_wq;
} pipe_t;

/* FIFO support shared with the anonymous pipe implementation. */
extern struct file_operations fifo_file_ops;
void fifo_inode_cleanup(inode_t *inode);

#endif
