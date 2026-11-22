#ifndef OS_PIPE_H
#define OS_PIPE_H

#include <stdint.h>
#include "lib/wait_queue.h"

#define PIPE_BUFSIZE     (4096 * 4)

typedef struct pipe
{
    uint32_t readers;
    uint32_t writers;
    uint32_t reader_generation;
    uint32_t writer_generation;
    bool named;
    spinlock_t lock;
    mutex_t write_lock;
    uint32_t buf_head;
    uint32_t buf_tail;
    wait_queue_t read_wq;
    wait_queue_t write_wq;
    wait_queue_t open_wq;
    char buf[PIPE_BUFSIZE];
} pipe_t;

/* FIFO support shared with the anonymous pipe implementation. */
extern struct file_operations fifo_file_ops;
void fifo_inode_cleanup(inode_t *inode);

#endif
