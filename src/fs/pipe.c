#include "fs/fs.h"
#include "fs/pipe.h"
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

static int pipe_delete(struct inode *dir){
    if (dir->private_data)
        kfree(dir->private_data);
    return 0;
}

ssize_t pipe_read(struct file *file, char __user *buf, size_t len, UNUSED int64_t *ppos)
{
    pipe_t *pipe = file->inode->private_data;
    size_t count = 0;
    char staged[PIPE_IO_STAGE_BYTES];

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
            spin_unlock(&pipe->lock);
            memcpy(buf + count, staged, copied);
            count += copied;
            /* A pipe read may return available data while the writer stays
             * open; waiting to fill len stalls interactive pipelines. */
            return count;
        }
        if (!pipe->writer_open) {
            spin_unlock(&pipe->lock);
            break;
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

ssize_t pipe_write(struct file *file, const char __user *buf,size_t len, UNUSED int64_t *ppos){
    pipe_t *pipe = file->inode->private_data;
    size_t count = 0;
    char staged[PIPE_IO_STAGE_BYTES];

    while (count < len) {
        size_t chunk = len - count;
        if (chunk > sizeof(staged))
            chunk = sizeof(staged);
        memcpy(staged, buf + count, chunk);
        size_t copied = 0;
        uint32_t newly_written = 0;
        spin_lock(&pipe->lock);
        while (copied < chunk) {
            if (!pipe->reader_open)
                break;
            uint32_t next = (pipe->buf_head + 1) % PIPE_BUFSIZE;
            if (next == pipe->buf_tail) {
                if (newly_written)
                    wake_up_all(&pipe->read_wq);
                newly_written = 0;
                spin_lock(&pipe->write_wq.lock);
                spin_unlock(&pipe->lock);
                if (sleep_on_interruptible_locked(&pipe->write_wq))
                    return count + copied ? (ssize_t)(count + copied) :
                                           OS_ERR_INTERRUPTED;
                spin_lock(&pipe->lock);
                continue;
            }
            pipe->buf[pipe->buf_head] = staged[copied++];
            pipe->buf_head = next;
            newly_written++;
        }
        if (newly_written)
            wake_up_all(&pipe->read_wq);
        spin_unlock(&pipe->lock);
        count += copied;
        if (copied < chunk) {
            signal_queue(get_current(), SIGPIPE);
            return count ? (ssize_t)count : OS_ERR_BROKEN_PIPE;
        }
    }
    return count;
}

static int pipe_release(struct inode *inode, struct file *file){
    pipe_t *pipe = inode->private_data;
    spin_lock(&pipe->lock);
    if ((file->flags & O_ACCMODE) == O_RDONLY)
        pipe->reader_open = false;
    else
        pipe->writer_open = false;
    /* Keep the pipe alive until both queues have been woken: the other
     * endpoint may close and drop the last inode reference concurrently. */
    wake_up_all(&pipe->read_wq);
    wake_up_all(&pipe->write_wq);
    spin_unlock(&pipe->lock);
    return 0;
}

static inode_operations_t pipe_inode_ops = {
    .create = NULL,
    .delete = pipe_delete,
    .lookup = NULL,
    .mkdir = NULL,
    .rename = NULL,
    .rmdir = NULL,
    .setattr = NULL,
    .unlink = NULL  
};

static file_operations_t pipe_file_ops = {
    .fsync = NULL,
    .open = NULL,
    .read = pipe_read,
    .readdir = NULL,
    .release = pipe_release,
    .write = pipe_write
};

static pipe_t *new_pipe(void){
    pipe_t *new = kmalloc(sizeof(pipe_t));
    if (!new)
        return NULL;
    new->reader_open = true;
    new->writer_open = true;
    spin_lock_init(&new->lock);
    new->buf_head = new->buf_tail = 0;
    wait_queue_init(&new->read_wq);
    wait_queue_init(&new->write_wq);
    return new;
}

static inode_t *pipe_new_inode(pipe_t *pipe){
    if (!pipe)
        return NULL;
    inode_t *new = kmalloc(sizeof(inode_t));
    if (!new)
        return NULL;
    
    new->ino = 0;
    new->size = 0;
    new->sb = NULL;
    new->deleting = false;
    new->mode = S_IFIFO;

    new->default_file_ops = &pipe_file_ops;
    new->inode_ops = &pipe_inode_ops;
    new->private_data = pipe;

    mutex_init(&new->i_data_lock);
    rwlock_init(&new->i_meta_lock);
    
    atomic_set(&new->refcount,2);
    atomic_set(&new->link_count,1);
    INIT_LIST_HEAD(&new->lru_node);
    return new;
}

int sys_pipe(int pipe_buf[2]){
    pcb_t *current = get_current();
    if (!user_buffer_accessible(current->cr3, pipe_buf,
                                2 * sizeof(*pipe_buf), true))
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
    pipe_t *pipe = new_pipe();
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
    atomic_set(&file1->refcount,1);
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
    atomic_set(&file2->refcount,1);

    current->fds[a].file = file1;
    current->fds[a].flags = 0;
    current->fds[b].file = file2;
    current->fds[b].flags = 0;

    pipe_buf[0] = a;
    pipe_buf[1] = b;
    return 0;
out_file1:
    kfree(file1);
out_inode:
    kfree(inode);
out_pipe:
    kfree(pipe);
    return OS_ERR_NO_MEMORY;
}
