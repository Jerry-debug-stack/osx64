#include "fs/fs.h"
#include "fs/pipe.h"
#include "fs/poll.h"
#include "upoll.h"
#include "fs/fcntl.h"
#include "const.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "task.h"
#include "uconst.h"

/* A user page may fault during a copy. Stage it outside the pipe spinlock;
 * the pipe ring lock serializes readers and VFS serializes writers. */
#define PIPE_IO_STAGE_BYTES 1024

int fd_alloc(pcb_t *proc);

void fifo_inode_cleanup(inode_t *inode)
{
    if (inode && inode->fifo_data) {
        kfree(inode->fifo_data);
        inode->fifo_data = NULL;
    }
}

static int pipe_delete(struct inode *dir)
{
    if (dir->private_data)
        kfree(dir->private_data);
    return 0;
}

static pipe_t *new_pipe(bool named)
{
    pipe_t *new = kmalloc(sizeof(pipe_t));
    if (!new)
        return NULL;
    memset(new, 0, sizeof(*new));
    new->named = named;
    new->readers = named ? 0 : 1;
    new->writers = named ? 0 : 1;
    spin_lock_init(&new->lock);
    mutex_init(&new->write_lock);
    new->buf_head = new->buf_tail = 0;
    wait_queue_init(&new->read_wq);
    wait_queue_init(&new->write_wq);
    wait_queue_init(&new->open_wq);
    return new;
}

static pipe_t *pipe_state(inode_t *inode)
{
    if (!inode)
        return NULL;
    return inode->fifo_data ? (pipe_t *)inode->fifo_data : (pipe_t *)inode->private_data;
}

ssize_t pipe_read(struct file *file, char *buf, size_t len, UNUSED int64_t *ppos)
{
    pipe_t *pipe = pipe_state(file->inode);
    size_t count = 0;
    char staged[PIPE_IO_STAGE_BYTES];

    if (!pipe)
        return OS_ERR_BAD_FD;
    while (count < len) {
        size_t chunk = len - count;
        if (chunk > sizeof(staged))
            chunk = sizeof(staged);
        size_t copied = 0;
        spin_lock(&pipe->lock);
        while (copied < chunk && pipe->buf_head != pipe->buf_tail) {
            staged[copied++] = pipe->buf[pipe->buf_tail];
            pipe->buf_tail = (pipe->buf_tail + 1) % PIPE_BUFSIZE;
        }
        if (copied) {
            wake_up_all(&pipe->write_wq);
            poll_notify();
            spin_unlock(&pipe->lock);
            memcpy(buf + count, staged, copied);
            count += copied;
            return count;
        }
        if (pipe->writers == 0) {
            spin_unlock(&pipe->lock);
            break;
        }
        if (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK) {
            spin_unlock(&pipe->lock);
            return count ? (ssize_t)count : OS_ERR_AGAIN;
        }
        if (signal_pending_unblocked(get_current())) {
            spin_unlock(&pipe->lock);
            return count ? (ssize_t)count : OS_ERR_INTERRUPTED;
        }
        spin_lock(&pipe->read_wq.lock);
        spin_unlock(&pipe->lock);
        if (sleep_on_interruptible_locked(&pipe->read_wq))
            return count ? (ssize_t)count : OS_ERR_INTERRUPTED;
    }
    return count;
}

ssize_t pipe_write(struct file *file, const char __user *buf, size_t len, UNUSED int64_t *ppos)
{
    pipe_t *pipe = pipe_state(file->inode);
    size_t count = 0;
    char staged[PIPE_IO_STAGE_BYTES];
    int result = 0;

    if (!pipe)
        return OS_ERR_BAD_FD;
    mutex_lock(&pipe->write_lock);
    while (count < len) {
        size_t chunk = len - count;
        if (chunk > sizeof(staged))
            chunk = sizeof(staged);
        memcpy(staged, buf + count, chunk);
        size_t copied = 0;
        uint32_t newly_written = 0;
        spin_lock(&pipe->lock);
        while (copied < chunk) {
            if (pipe->readers == 0)
                break;
            uint32_t next = (pipe->buf_head + 1) % PIPE_BUFSIZE;
            if (next == pipe->buf_tail) {
                if (newly_written) {
                    wake_up_all(&pipe->read_wq);
                    poll_notify();
                }
                newly_written = 0;
                if (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_NONBLOCK) {
                    spin_unlock(&pipe->lock);
                    result = (count + copied) ? (int)(count + copied) : OS_ERR_AGAIN;
                    goto out;
                }
                spin_lock(&pipe->write_wq.lock);
                spin_unlock(&pipe->lock);
                if (sleep_on_interruptible_locked(&pipe->write_wq)) {
                    result = (count + copied) ? (int)(count + copied) : OS_ERR_INTERRUPTED;
                    goto out;
                }
                spin_lock(&pipe->lock);
                continue;
            }
            pipe->buf[pipe->buf_head] = staged[copied++];
            pipe->buf_head = next;
            newly_written++;
        }
        if (newly_written) {
            wake_up_all(&pipe->read_wq);
            poll_notify();
        }
        spin_unlock(&pipe->lock);
        count += copied;
        if (copied < chunk) {
            signal_queue(get_current(), SIGPIPE);
            result = count ? (int)count : OS_ERR_BROKEN_PIPE;
            goto out;
        }
    }
    result = (int)count;
out:
    mutex_unlock(&pipe->write_lock);
    return result;
}

static int pipe_release(struct inode *inode, struct file *file)
{
    pipe_t *pipe = pipe_state(inode);
    if (!pipe)
        return OS_ERR_BAD_FD;
    spin_lock(&pipe->lock);
    if (file->fifo_counted) {
        if ((__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE) == O_RDONLY) {
            if (pipe->readers)
                pipe->readers--;
        } else {
            if (pipe->writers)
                pipe->writers--;
        }
        file->fifo_counted = false;
    }
    wake_up_all(&pipe->read_wq);
    wake_up_all(&pipe->write_wq);
    wake_up_all(&pipe->open_wq);
    poll_notify();
    spin_unlock(&pipe->lock);
    return 0;
}

static int fifo_open(struct inode *inode, struct file *file)
{
    if (!inode || (inode->mode & S_IFMT) != S_IFIFO)
        return OS_ERR_INVALID;

    pipe_t *pipe = inode->fifo_data;
    if (!pipe) {
        write_lock(&inode->i_meta_lock);
        pipe = inode->fifo_data;
        if (!pipe) {
            pipe = new_pipe(true);
            if (!pipe) {
                write_unlock(&inode->i_meta_lock);
                return OS_ERR_NO_MEMORY;
            }
            inode->fifo_data = pipe;
        }
        write_unlock(&inode->i_meta_lock);
    }

    int flags = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE);
    int access = flags & O_ACCMODE;
    bool nonblock = flags & O_NONBLOCK;

    if (access == O_RDONLY) {
        spin_lock(&pipe->lock);
        pipe->readers++;
        pipe->reader_generation++;
        file->fifo_counted = true;
        uint32_t wait_generation = pipe->writer_generation;
        /* A writer that opens and closes before this task is scheduled must
         * still satisfy the blocking open.  Checking only writers == 0 would
         * make that reader sleep forever. */
        while (pipe->writers == 0 && !nonblock && pipe->writer_generation == wait_generation) {
            spin_lock(&pipe->open_wq.lock);
            spin_unlock(&pipe->lock);
            if (sleep_on_interruptible_locked(&pipe->open_wq)) {
                spin_lock(&pipe->lock);
                wake_up_all(&pipe->open_wq);
                poll_notify();
                spin_unlock(&pipe->lock);
                return OS_ERR_INTERRUPTED;
            }
            spin_lock(&pipe->lock);
        }
        wake_up_all(&pipe->open_wq);
        poll_notify();
        spin_unlock(&pipe->lock);
        return 0;
    }

    if (access == O_WRONLY) {
        spin_lock(&pipe->lock);
        pipe->writers++;
        pipe->writer_generation++;
        file->fifo_counted = true;
        uint32_t wait_generation = pipe->reader_generation;
        while (pipe->readers == 0 && !nonblock && pipe->reader_generation == wait_generation) {
            spin_lock(&pipe->open_wq.lock);
            spin_unlock(&pipe->lock);
            if (sleep_on_interruptible_locked(&pipe->open_wq)) {
                spin_lock(&pipe->lock);
                wake_up_all(&pipe->open_wq);
                poll_notify();
                spin_unlock(&pipe->lock);
                return OS_ERR_INTERRUPTED;
            }
            spin_lock(&pipe->lock);
        }
        if (pipe->readers == 0 && nonblock) {
            wake_up_all(&pipe->open_wq);
            poll_notify();
            spin_unlock(&pipe->lock);
            return OS_ERR_NO_DEVICE;
        }
        wake_up_all(&pipe->open_wq);
        poll_notify();
        spin_unlock(&pipe->lock);
        return 0;
    }

    return OS_ERR_INVALID;
}

static inode_operations_t pipe_inode_ops = {.create = NULL,
                                            .delete = pipe_delete,
                                            .lookup = NULL,
                                            .mkdir = NULL,
                                            .rename = NULL,
                                            .rmdir = NULL,
                                            .setattr = NULL,
                                            .unlink = NULL};

static unsigned pipe_poll(struct file *file)
{
    pipe_t *pipe = pipe_state(file->inode);
    if (!pipe)
        return OS_POLLERR;
    unsigned ready = 0;
    int access = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE;
    spin_lock(&pipe->lock);
    if (access != O_WRONLY) {
        if (pipe->buf_head != pipe->buf_tail || !pipe->writers)
            ready |= OS_POLLIN;
        if (!pipe->writers)
            ready |= OS_POLLHUP;
    }
    if (access != O_RDONLY) {
        if (!pipe->readers)
            ready |= OS_POLLERR;
        else if ((pipe->buf_head + 1) % PIPE_BUFSIZE != pipe->buf_tail)
            ready |= OS_POLLOUT;
    }
    spin_unlock(&pipe->lock);
    return ready;
}

static file_operations_t pipe_file_ops = {.fsync = NULL,
                                          .open = NULL,
                                          .read = pipe_read,
                                          .readdir = NULL,
                                          .release = pipe_release,
                                          .poll = pipe_poll,
                                          .write = pipe_write};

file_operations_t fifo_file_ops = {.fsync = NULL,
                                   .open = fifo_open,
                                   .read = pipe_read,
                                   .readdir = NULL,
                                   .release = pipe_release,
                                   .poll = pipe_poll,
                                   .write = pipe_write};

static inode_t *pipe_new_inode(pipe_t *pipe)
{
    if (!pipe)
        return NULL;
    inode_t *new = kmalloc(sizeof(inode_t));
    if (!new)
        return NULL;

    new->ino = 0;
    new->data_cache = NULL;
    new->size = 0;
    new->sb = NULL;
    new->deleting = false;
    new->mode = S_IFIFO;

    new->default_file_ops = &pipe_file_ops;
    new->inode_ops = &pipe_inode_ops;
    new->private_data = pipe;
    new->fifo_data = NULL;

    mutex_init(&new->i_data_lock);
    rwlock_init(&new->i_meta_lock);

    atomic_set(&new->refcount, 2);
    atomic_set(&new->link_count, 1);
    INIT_LIST_HEAD(&new->lru_node);
    return new;
}

int sys_pipe(int pipe_buf[2])
{
    pcb_t *current = get_current();
    if (!user_buffer_accessible(current->cr3, pipe_buf, 2 * sizeof(*pipe_buf), true))
        return OS_ERR_BAD_ADDRESS;
    int a = fd_alloc(current);
    if (a < 0)
        return OS_ERR_TOO_MANY_FILES;
    /* fd_alloc found the lowest free slot; find the next without publishing
     * a temporary non-file pointer in the descriptor table. */
    int b = a + 1;
    while (b < NR_OPEN_DEFAULT && current->fds[b].file)
        b++;
    if (b == NR_OPEN_DEFAULT)
        return OS_ERR_TOO_MANY_FILES;
    pipe_t *pipe = new_pipe(false);
    if (!pipe)
        return OS_ERR_NO_MEMORY;
    inode_t *inode = pipe_new_inode(pipe);
    if (!inode)
        goto out_pipe;
    file_t *file1 = kmalloc(sizeof(file_t));
    if (!file1)
        goto out_inode;
    file1->dentry = NULL;
    file1->file_ops = &pipe_file_ops;
    file1->flags = O_RDONLY;
    file1->inode = inode;
    mutex_init(&file1->lock);
    file1->pos = 0;
    file1->private_data = NULL;
    atomic_set(&file1->refcount, 1);
    file_t *file2 = kmalloc(sizeof(file_t));
    if (!file2)
        goto out_file1;
    file2->dentry = NULL;
    file2->file_ops = &pipe_file_ops;
    file2->flags = O_WRONLY;
    file2->inode = inode;
    mutex_init(&file2->lock);
    file2->pos = 0;
    file2->private_data = NULL;
    atomic_set(&file2->refcount, 1);

    file1->fifo_counted = true;
    file2->fifo_counted = true;
    current->fds[a].file = file1;
    current->fds[a].flags = 0;
    current->fds[b].file = file2;
    current->fds[b].flags = 0;

    int pair[2] = {a, b};
    if (copy_to_user(pipe_buf, pair, sizeof(pair)) == 0)
        return 0;
    (void)sys_close(b);
    (void)sys_close(a);
    return OS_ERR_BAD_ADDRESS;
out_file1:
    kfree(file1);
out_inode:
    kfree(inode);
out_pipe:
    kfree(pipe);
    return OS_ERR_NO_MEMORY;
}
