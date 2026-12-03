#ifndef PTY_H
#define PTY_H

#include <stdint.h>
#include <stddef.h>
#include "lib/safelist.h"
#include "lib/wait_queue.h"
#include "uterminal.h"

struct file;
struct pcb;

/* 0-7: display, 8: COM1. 9-31: dynamically claimed remote PTYs.
 * The cap bounds memory use even if every PTY slot has been used once. */
#define PTY_LOCAL_COUNT 9
#define PTY_COUNT 32
#define PTY_BUFSIZE 4096
#define PTY_INPUT_BUFSIZE 16384

#define LINE_MAX TTY_CANONICAL_LINE_MAX
#define LINE_QUEUE_SIZE 128

struct line_discipline {
    /* Current canonical edit and overflow state. */
    char line_buf[LINE_MAX]; // 当前编辑行
    int line_pos;            // 当前行长度
    bool line_overflow;      // 超长行丢弃至下一个换行
    bool raw_overflow;       // raw input was lost; report before data
    bool queue_overflow;     // completed lines were lost
    bool literal_next;       // VLNEXT: quote the next byte
    /* Completed records remain owned by this queue until consumed. */
    char *completed_lines[LINE_QUEUE_SIZE]; // 已完成行队列（指针）
    bool completed_eof[LINE_QUEUE_SIZE];    // EOF is a one-shot read event
    size_t completed_lengths[LINE_QUEUE_SIZE];
    size_t completed_offsets[LINE_QUEUE_SIZE];
    int completed_head;
    int completed_tail;
    uint32_t input_epoch;
    spinlock_t lock;
    termios_t termios;
};

typedef struct pty_pair {
    /* Slot ownership, foreground group and terminal mode. */
    int index;
    bool allocated; // 是否已分配（主设备至少打开过一次）
    int master_ref; // 主设备打开计数
    int slave_ref;  // 从设备打开计数
    uint64_t mode_version;
    int foreground_pgid;
    uint16_t rows;
    uint16_t columns;
    /* Master-to-slave and slave-to-master byte rings. */
    char m2s_buf[PTY_INPUT_BUFSIZE];
    uint32_t m2s_head;
    uint32_t m2s_tail;
    // slave -> master 缓冲区
    char s2m_buf[PTY_BUFSIZE];
    uint32_t s2m_head;
    uint32_t s2m_tail;
    bool s2m_previous_cr;
    /* Lock, line discipline and blocked endpoint waiters. */
    spinlock_t lock;
    struct line_discipline ldisc;
    wait_queue_t wq_s_r;
    wait_queue_t wq_s_w;
} pty_pair_t;

int pty_init(void);
int pty_getindex(struct file *file);
int pty_getattr(struct file *file, termios_t *settings);
int pty_setattr(struct file *file, const termios_t *settings);
int pty_getsize(struct file *file, tty_size_t *size);
int pty_setsize(struct file *file, const tty_size_t *size);
int pty_get_foreground(struct file *file);
int pty_set_foreground(struct file *file, int pgid);
void pty_restore_task_mode(struct pcb *task);

#endif
