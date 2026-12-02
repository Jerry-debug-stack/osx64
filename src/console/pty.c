#include "const.h"
#include "fs/fs.h"
#include "fs/pty.h"
#include "fs/devfs.h"
#include "fs/fcntl.h"
#include "fs/poll.h"
#include "upoll.h"
#include "mm/mm.h"
#include "lib/io.h"
#include "lib/string.h"
#include "uconst.h"
#include "uutf8.h"
#include "uwidth.h"
#include "view/view.h"
#include "task.h"

/* Pair storage is allocated on first use and retained as a bounded cache.
 * tty_restore_pair can outlive a closed fd, so freeing pairs here would make
 * task exit dereference stale memory. The slot itself is reusable when both
 * master and slave references reach zero. */
static pty_pair_t *pty_pairs[PTY_COUNT];
static spinlock_t pty_slots_lock;
static bool pty_initialized;
static struct file_operations pty_slave_fops;
static void ldisc_init(struct line_discipline *ld);

static pty_pair_t *pty_pair_get(int index)
{
    pty_pair_t *pair = __atomic_load_n(&pty_pairs[index], __ATOMIC_ACQUIRE);
    if (pair) return pair;
    pty_pair_t *fresh = kmalloc(sizeof(*fresh));
    if (!fresh) return NULL;
    memset(fresh, 0, sizeof(*fresh));
    fresh->index = index;
    spin_lock_init(&fresh->lock);
    ldisc_init(&fresh->ldisc);
    wait_queue_init(&fresh->wq_s_r);
    wait_queue_init(&fresh->wq_s_w);
    spin_lock(&pty_slots_lock);
    pair = pty_pairs[index];
    if (!pair) {
        __atomic_store_n(&pty_pairs[index], fresh, __ATOMIC_RELEASE);
        pair = fresh;
    }
    spin_unlock(&pty_slots_lock);
    if (pair != fresh) kfree(fresh);
    return pair;
}

static void ldisc_default_settings(struct line_discipline *ld)
{
    ld->termios.c_iflag = ICRNL;
    ld->termios.c_oflag = OPOST | ONLCR;
    ld->termios.c_lflag = ECHO | ICANON | ISIG | ECHOE | ECHOK | IEXTEN;
    ld->termios.c_cc[VINTR] = 3;   /* Ctrl+C / ETX */
    ld->termios.c_cc[VERASE] = 0x7f;
    ld->termios.c_cc[VEOF] = 4;    /* Ctrl+D / EOT */
    ld->termios.c_cc[VQUIT] = 0x1c;
    ld->termios.c_cc[VSUSP] = 0x1a;
    ld->termios.c_cc[VKILL] = 0x15;
    ld->termios.c_cc[VWERASE] = 0x17;
    ld->termios.c_cc[VLNEXT] = 0x16;
    ld->termios.c_cc[VREPRINT] = 0x12;
    ld->termios.c_cc[VDISCARD] = 0x0f;
    ld->termios.c_cc[VSTART] = 0x11;
    ld->termios.c_cc[VSTOP] = 0x13;
}

static void ldisc_init(struct line_discipline *ld)
{
    memset(ld, 0, sizeof(*ld));
    spin_lock_init(&ld->lock);
    ldisc_default_settings(ld);
}

/* ldisc.lock held; detach queued input when reusing a PTY or reporting loss. */
static size_t ldisc_flush_input(pty_pair_t *pair,
                                char *retired[LINE_QUEUE_SIZE])
{
    struct line_discipline *ld = &pair->ldisc;
    size_t count = 0;
    while (ld->completed_tail != ld->completed_head) {
        char *line = ld->completed_lines[ld->completed_tail];
        if (line)
            retired[count++] = line;
        ld->completed_lines[ld->completed_tail] = NULL;
        ld->completed_eof[ld->completed_tail] = false;
        ld->completed_lengths[ld->completed_tail] = 0;
        ld->completed_offsets[ld->completed_tail] = 0;
        ld->completed_tail = (ld->completed_tail + 1) % LINE_QUEUE_SIZE;
    }
    ld->completed_head = ld->completed_tail = 0;
    ld->input_epoch++;
    ld->line_pos = 0;
    ld->line_overflow = false;
    ld->raw_overflow = false;
    ld->queue_overflow = false;
    pair->m2s_head = pair->m2s_tail = 0;
    return count;
}

/* ldisc.lock and pair->lock held. */
static size_t pty_release_if_unused(pty_pair_t *pair,
                                    char *retired[LINE_QUEUE_SIZE])
{
    if (pair->master_ref || pair->slave_ref)
        return 0;
    size_t count = ldisc_flush_input(pair, retired);
    pair->allocated = false;
    __atomic_store_n(&pair->foreground_pgid, 0, __ATOMIC_RELEASE);
    return count;
}

/* Remote PTYs feed terminal emulators, which need CR before a bare LF to
 * begin the next line at column zero. Local display/COM1 masters already
 * handle their own rendering. Both echo and slave output use this queue. */
static bool pty_output_put_locked(pty_pair_t *pair, char c)
{
    uint32_t next = (pair->s2m_head + 1) % PTY_BUFSIZE;
    if (next == pair->s2m_tail) return false;
    bool add_cr = (pair->ldisc.termios.c_oflag & (OPOST | ONLCR)) ==
                       (OPOST | ONLCR) &&
                  c == '\n' && !pair->s2m_previous_cr;
    if (add_cr) {
        uint32_t after = (next + 1) % PTY_BUFSIZE;
        if (after == pair->s2m_tail) return false;
        pair->s2m_buf[pair->s2m_head] = '\r';
        pair->s2m_buf[next] = '\n';
        pair->s2m_head = after;
    } else {
        pair->s2m_buf[pair->s2m_head] = c;
        pair->s2m_head = next;
    }
    pair->s2m_previous_cr = c == '\r';
    return true;
}

static void ldisc_echo(struct pty_pair *pair, const char *data, size_t len)
{
    // 将数据写入 s2m 缓冲区（回显）
    spin_lock(&pair->lock);
    for (size_t i = 0; i < len; i++)
        if (!pty_output_put_locked(pair, data[i])) break;
    spin_unlock(&pair->lock);
}

static int ldisc_codepoint_width(const char *text, size_t length)
{
    uint32_t cp;
    if (!os_utf8_decode((const unsigned char *)text, length, &cp))
        return 1;
    /* The line discipline does not track tab stops; keep the old one-cell
     * erase behavior instead of treating a tab as a zero-width control. */
    if (cp == '\t') return 1;
    int width = os_char_width(cp);
    return width > 0 ? width : 0;
}

static void ldisc_echo_erase(pty_pair_t *pair, int columns, bool clear)
{
    for (int n = 0; n < columns; n++)
        ldisc_echo(pair, clear ? "\b \b" : "\b", clear ? 3 : 1);
}

static void ldisc_input(struct pty_pair *pair, const char *data, size_t len)
{
    struct line_discipline *ld = &pair->ldisc;
    spin_lock(&ld->lock);
    bool new_lines = false;
    int signal_group = 0;
    int signal_number = 0;

    for (size_t i = 0; i < len; i++) {
        char c = data[i];
        if (c == '\r' && (ld->termios.c_iflag & IGNCR))
            continue;
        if (c == '\r' && (ld->termios.c_iflag & ICRNL))
            c = '\n';
        else if (c == '\n' && (ld->termios.c_iflag & INLCR))
            c = '\r';

        if (ld->literal_next) {
            ld->literal_next = false;
        } else if ((ld->termios.c_lflag & IEXTEN) &&
                   ld->termios.c_cc[VLNEXT] &&
                   (unsigned char)c == ld->termios.c_cc[VLNEXT]) {
            ld->literal_next = true;
            continue;
        }

        if ((ld->termios.c_lflag & ISIG) &&
            ((ld->termios.c_cc[VINTR] &&
              (unsigned char)c == ld->termios.c_cc[VINTR]) ||
             (ld->termios.c_cc[VQUIT] &&
              (unsigned char)c == ld->termios.c_cc[VQUIT]))) {
            if (!(ld->termios.c_lflag & NOFLSH)) {
                ld->line_pos = 0;
                ld->line_overflow = false;
                ld->raw_overflow = false;
                ld->literal_next = false;
                pair->m2s_head = pair->m2s_tail = 0;
            }
            signal_group = __atomic_load_n(&pair->foreground_pgid,
                                            __ATOMIC_ACQUIRE);
            signal_number = (unsigned char)c == ld->termios.c_cc[VINTR] ?
                            SIGINT : SIGQUIT;
            if (ld->termios.c_lflag & ECHO)
                ldisc_echo(pair, signal_number == SIGINT ? "^C\n" : "^\\\n",
                           signal_number == SIGINT ? 3 : 3);
            new_lines = true;
            continue;
        }
        if (ld->raw_overflow || ld->queue_overflow)
            continue;
        /* Preserve arrival order across osh's raw/canonical toggles.  Input
         * already queued under one mode stays in that mode until drained;
         * otherwise a later canonical line could overtake raw bytes. */
        bool canonical = (ld->termios.c_lflag & ICANON) != 0;
        if (pair->m2s_head != pair->m2s_tail)
            canonical = false;
        else if (ld->completed_head != ld->completed_tail || ld->line_pos ||
                 ld->line_overflow)
            canonical = true;
        if (!canonical) {
            uint32_t next = (pair->m2s_head + 1) % PTY_INPUT_BUFSIZE;
            if (!ld->raw_overflow && next != pair->m2s_tail) {
                pair->m2s_buf[pair->m2s_head] = c;
                pair->m2s_head = next;
                new_lines = true;
                if (ld->termios.c_lflag & ECHO)
                    ldisc_echo(pair, &c, 1);
            } else {
                /* Never let a truncated command execute as though complete. */
                ld->raw_overflow = true;
                new_lines = true;
            }
            continue;
        }
        bool eof = ld->termios.c_cc[VEOF] &&
                   (unsigned char)c == ld->termios.c_cc[VEOF];
        if (c == '\n' || eof) {
            /* VFS serializes master writes through i_data_lock.  A slave
             * reader may drain queued lines while we drop this lock, but
             * cannot change the line currently being edited. */
            size_t line_len = ld->line_pos;
            bool overflow = ld->line_overflow;
            ld->line_pos = 0;
            ld->line_overflow = false;
            /* VEOF is not delivered as data, but leave the next output on
             * a new display line after the current input. */
            if (ld->termios.c_lflag & ECHO) {
                ldisc_echo(pair, "\n", 1);
            }
            int next = (ld->completed_head + 1) % LINE_QUEUE_SIZE;
            if (next != ld->completed_tail) {
                if (overflow) {
                    /* A NULL entry reports an overflow at this line's place
                     * in the input stream; no command prefix is delivered. */
                    ld->completed_lines[ld->completed_head] = NULL;
                    ld->completed_eof[ld->completed_head] = false;
                    ld->completed_lengths[ld->completed_head] = 0;
                    ld->completed_offsets[ld->completed_head] = 0;
                    ld->completed_head = next;
                    new_lines = true;
                } else if (eof && line_len == 0) {
                    /* EOF after an empty canonical line is one zero-byte read. */
                    ld->completed_lines[ld->completed_head] = NULL;
                    ld->completed_eof[ld->completed_head] = true;
                    ld->completed_lengths[ld->completed_head] = 0;
                    ld->completed_offsets[ld->completed_head] = 0;
                    ld->completed_head = next;
                    new_lines = true;
                } else {
                    char completed[LINE_MAX];
                    memcpy(completed, ld->line_buf, line_len);
                    uint32_t epoch = ld->input_epoch;
                    spin_unlock(&ld->lock);
                    char *line = kmalloc(line_len + !eof);
                    if (line) {
                        memcpy(line, completed, line_len);
                        if (!eof)
                            line[line_len] = '\n';
                    }
                    spin_lock(&ld->lock);
                    if (epoch != ld->input_epoch) {
                        spin_unlock(&ld->lock);
                        if (line)
                            kfree(line);
                        spin_lock(&ld->lock);
                        continue;
                    }
                    if (line) {
                        /* The live master file prevents final release.  Only
                         * the slave can alter this queue, by making more room. */
                        ld->completed_lines[ld->completed_head] = line;
                        ld->completed_eof[ld->completed_head] = false;
                        ld->completed_lengths[ld->completed_head] = line_len + !eof;
                        ld->completed_offsets[ld->completed_head] = 0;
                        ld->completed_head = (ld->completed_head + 1) % LINE_QUEUE_SIZE;
                        new_lines = true;
                    } else {
                        ld->queue_overflow = true;
                        new_lines = true;
                    }
                }
            } else {
                ld->queue_overflow = true;
                new_lines = true;
            }
        } else if (ld->line_overflow) {
            /* Discard the entire line after its first excess byte. */
        } else if ((ld->termios.c_lflag & IEXTEN) &&
                   ld->termios.c_cc[VKILL] &&
                   (unsigned char)c == ld->termios.c_cc[VKILL]) {
            int erased = ld->line_pos;
            ld->line_pos = 0;
            if ((ld->termios.c_lflag & ECHO) && erased &&
                (ld->termios.c_lflag & ECHOK))
                ldisc_echo(pair, "^U\n", 3);
        } else if ((ld->termios.c_lflag & IEXTEN) &&
                   ld->termios.c_cc[VWERASE] &&
                   (unsigned char)c == ld->termios.c_cc[VWERASE]) {
            int end = ld->line_pos;
            int columns = 0;
            while (end > 0) {
                size_t start = os_utf8_prev(ld->line_buf, (size_t)end);
                char ch = ld->line_buf[start];
                if (ch != ' ' && ch != '\t') break;
                columns += ldisc_codepoint_width(ld->line_buf + start,
                                                 end - (int)start);
                end = (int)start;
            }
            while (end > 0) {
                size_t start = os_utf8_prev(ld->line_buf, (size_t)end);
                char ch = ld->line_buf[start];
                if (ch == ' ' || ch == '\t') break;
                columns += ldisc_codepoint_width(ld->line_buf + start,
                                                 end - (int)start);
                end = (int)start;
            }
            ld->line_pos = end;
            if ((ld->termios.c_lflag & ECHO) && columns)
                ldisc_echo_erase(pair, columns,
                                 (ld->termios.c_lflag & ECHOE) != 0);
        } else if ((ld->termios.c_lflag & IEXTEN) &&
                   ld->termios.c_cc[VREPRINT] &&
                   (unsigned char)c == ld->termios.c_cc[VREPRINT]) {
            if (ld->termios.c_lflag & ECHO) {
                ldisc_echo(pair, "\n", 1);
                ldisc_echo(pair, ld->line_buf, (size_t)ld->line_pos);
            }
        } else if (c == '\b' || (unsigned char)c == ld->termios.c_cc[VERASE]) {
            // 退格
            if (ld->line_pos > 0) {
                size_t start = os_utf8_prev(ld->line_buf,
                                            (size_t)ld->line_pos);
                int columns = ldisc_codepoint_width(ld->line_buf + start,
                                                     ld->line_pos - (int)start);
                ld->line_pos = (int)start;
                if (ld->termios.c_lflag & ECHO) {
                    ldisc_echo_erase(pair, columns,
                                     (ld->termios.c_lflag & ECHOE) != 0);
                }
            }
        } else {
            // 普通字符
            if (ld->line_pos < LINE_MAX - 1) {
                ld->line_buf[ld->line_pos++] = c;
                if (ld->termios.c_lflag & ECHO) {
                    ldisc_echo(pair, &c, 1);
                }
            } else
                ld->line_overflow = true;
        }
    }
    if (new_lines){
        wake_up_all(&pair->wq_s_r);
    }
    poll_notify();
    spin_unlock(&ld->lock);
    if (signal_group > 0 && signal_number)
        sys_kill(-signal_group, signal_number);
}

int pty_get_foreground(struct file *file)
{
    if (!file || file->file_ops != &pty_slave_fops) return -1;
    pty_pair_t *pair = file->private_data;
    return __atomic_load_n(&pair->foreground_pgid, __ATOMIC_ACQUIRE);
}

int pty_set_foreground(struct file *file, int pgid)
{
    if (!file || file->file_ops != &pty_slave_fops || pgid <= 0)
        return -1;
    pty_pair_t *pair = file->private_data;
    __atomic_store_n(&pair->foreground_pgid, pgid, __ATOMIC_RELEASE);
    return 0;
}

static int pty_master_acquire(pty_pair_t *pair, struct file *file)
{
    spin_lock(&pair->lock);
    /* Remote masters are exclusive. A slave from a previous session must
     * also be gone before this slot can be reset and handed out again. */
    if (pair->index >= PTY_LOCAL_COUNT &&
        (pair->master_ref || pair->slave_ref)) {
        spin_unlock(&pair->lock);
        return -1;
    }
    if (!pair->allocated) {
        pair->allocated = true;
        pair->m2s_head = pair->m2s_tail = 0;
        pair->s2m_head = pair->s2m_tail = 0;
        pair->s2m_previous_cr = false;
        ldisc_init(&pair->ldisc);
        wait_queue_init(&pair->wq_s_r);
        wait_queue_init(&pair->wq_s_w);
        pair->mode_version++;
    }
    pair->master_ref++;
    spin_unlock(&pair->lock);
    file->private_data = pair;
    return 0;
}

static int pty_master_open(struct inode *inode, struct file *file)
{
    int idx = (int)(uintptr_t)inode->private_data;
    if (idx < 0 || idx >= PTY_COUNT)
        return -1;
    pty_pair_t *pair = pty_pair_get(idx);
    return pair ? pty_master_acquire(pair, file) : -1;
}

static int pty_clone_open(UNUSED struct inode *inode, struct file *file)
{
    for (int idx = PTY_LOCAL_COUNT; idx < PTY_COUNT; idx++) {
        pty_pair_t *pair = pty_pair_get(idx);
        if (!pair) return -1;
        if (pty_master_acquire(pair, file) == 0) return 0;
    }
    return -1;
}

static ssize_t pty_master_read(struct file *file, char *buf, size_t len, UNUSED loff_t *off)
{
    pty_pair_t *pair = file->private_data;
    size_t count = 0;
    char small[256];
    char *staged = small;

    if (!len)
        return 0;
    if (len > sizeof(small)) {
        /* At most PTY_BUFSIZE - 1 bytes can be queued.  Keep the normal
         * display-server read (255 bytes) on the stack. */
        size_t capacity = len < PTY_BUFSIZE ? len : PTY_BUFSIZE - 1;
        spin_lock(&pair->lock);
        bool empty = pair->s2m_head == pair->s2m_tail;
        spin_unlock(&pair->lock);
        if (empty)
            return 0;
        staged = kmalloc(capacity);
        if (!staged)
            return -1;
    }

    spin_lock(&pair->lock);
    while (count < len && pair->s2m_head != pair->s2m_tail) {
        staged[count++] = pair->s2m_buf[pair->s2m_tail];
        pair->s2m_tail = (pair->s2m_tail + 1) % PTY_BUFSIZE;
    }
    if (count){
        wake_up_all(&pair->wq_s_w);
        poll_notify();
    }
    spin_unlock(&pair->lock);

    if (count)
        memcpy(buf, staged, count);
    if (staged != small)
        kfree(staged);

    // 如果没有数据可读，返回0（非阻塞）
    return count;
}

static ssize_t pty_master_write(struct file *file, const char *buf, size_t len, UNUSED loff_t *off)
{
    struct pty_pair *pair = file->private_data;
    char staged[1024];
    size_t count = 0;

    /* VFS serializes writes to this inode.  Copy user bytes before taking
     * the line lock, and bound each line-lock hold on long writes. */
    while (count < len) {
        size_t chunk = len - count;
        if (chunk > sizeof(staged))
            chunk = sizeof(staged);
        memcpy(staged, buf + count, chunk);
        ldisc_input(pair, staged, chunk);
        count += chunk;
    }
    return len;
}

static int pty_master_release(UNUSED struct inode *inode, struct file *file)
{
    pty_pair_t *pair = file->private_data;
    char *retired[LINE_QUEUE_SIZE];

    /* Serialize EOF publication with the reader's empty-queue check. */
    spin_lock(&pair->ldisc.lock);
    spin_lock(&pair->lock);
    pair->master_ref--;
    bool last_master = pair->master_ref == 0 && pair->slave_ref > 0;
    size_t retired_count = pty_release_if_unused(pair, retired);
    spin_unlock(&pair->ldisc.lock);
    if (last_master) {
        wake_up_all(&pair->wq_s_r);
        wake_up_all(&pair->wq_s_w);
        poll_notify();
    }
    spin_unlock(&pair->lock);
    for (size_t i = 0; i < retired_count; i++)
        kfree(retired[i]);
    return 0;
}

static unsigned pty_master_poll(struct file *file)
{
    pty_pair_t *pair = file->private_data;
    unsigned ready = OS_POLLOUT;
    spin_lock(&pair->lock);
    if (pair->s2m_head != pair->s2m_tail || !pair->slave_ref)
        ready |= OS_POLLIN;
    if (!pair->slave_ref) ready |= OS_POLLHUP;
    spin_unlock(&pair->lock);
    return ready;
}

static struct file_operations pty_master_fops = {
    .open   = pty_master_open,
    .read   = pty_master_read,
    .write  = pty_master_write,
    .release = pty_master_release,
    .poll = pty_master_poll,
    .readdir = NULL
};

static struct file_operations pty_clone_fops = {
    .open = pty_clone_open,
    .read = pty_master_read,
    .write = pty_master_write,
    .release = pty_master_release,
    .poll = pty_master_poll,
};

static int pty_slave_open(struct inode *inode, struct file *file)
{
    int idx = (int)(uintptr_t)inode->private_data;
    if (idx < 0 || idx >= PTY_COUNT)
        return -1;
    pty_pair_t *pair = __atomic_load_n(&pty_pairs[idx], __ATOMIC_ACQUIRE);
    if (!pair) return -1;

    spin_lock(&pair->lock);
    if (!pair->allocated || pair->master_ref == 0) {
        spin_unlock(&pair->lock);
        return -1;
    }
    pair->slave_ref++;
    spin_unlock(&pair->lock);

    file->private_data = pair;
    return 0;
}

static ssize_t pty_slave_read(struct file *file, char *buf, size_t len, UNUSED loff_t *off)
{
    if (!len)
        return 0;
    struct pty_pair *pair = file->private_data;
    struct line_discipline *ld = &pair->ldisc;
    size_t count = 0;
    char staged[LINE_MAX];

    while(1){
        spin_lock(&ld->lock);
        if (signal_pending_unblocked(get_current())) {
            spin_unlock(&ld->lock);
            return OS_ERR_INTERRUPTED;
        }
        if (ld->raw_overflow || ld->queue_overflow) {
            char *retired[LINE_QUEUE_SIZE];
            size_t retired_count = ldisc_flush_input(pair, retired);
            spin_unlock(&ld->lock);
            for (size_t i = 0; i < retired_count; i++)
                kfree(retired[i]);
            return OS_ERR_TRUNCATED;
        }
        if (pair->m2s_head != pair->m2s_tail) {
            while (count < len && count < sizeof(staged) &&
                   pair->m2s_head != pair->m2s_tail) {
                staged[count++] = pair->m2s_buf[pair->m2s_tail];
                pair->m2s_tail = (pair->m2s_tail + 1) % PTY_INPUT_BUFSIZE;
            }
            spin_unlock(&ld->lock);
            memcpy(buf, staged, count);
            return count;
        }
        if (ld->completed_head == ld->completed_tail) {
            spin_lock(&pair->lock);
            bool no_master = pair->master_ref == 0;
            spin_unlock(&pair->lock);
            if (no_master) {
                spin_unlock(&ld->lock);
                return 0;
            }
            spin_lock(&pair->wq_s_r.lock);
            spin_unlock(&ld->lock);
            bool interrupted = sleep_on_interruptible_locked(&pair->wq_s_r);
            if (interrupted) return OS_ERR_INTERRUPTED;
            continue;
        }
        break;
    }

    int tail = ld->completed_tail;
    if (ld->completed_eof[tail]) {
        ld->completed_eof[tail] = false;
        ld->completed_lines[tail] = NULL;
        ld->completed_lengths[tail] = 0;
        ld->completed_offsets[tail] = 0;
        ld->completed_tail = (tail + 1) % LINE_QUEUE_SIZE;
        spin_unlock(&ld->lock);
        return 0;
    }
    char *line = ld->completed_lines[tail];
    if (!line) {
        ld->completed_tail = (tail + 1) % LINE_QUEUE_SIZE;
        spin_unlock(&ld->lock);
        return OS_ERR_TRUNCATED;
    }
    size_t remaining = ld->completed_lengths[tail] - ld->completed_offsets[tail];
    char *retired = NULL;
    count = remaining < len ? remaining : len;
    memcpy(staged, line + ld->completed_offsets[tail], count);
    if (count < remaining) {
        ld->completed_offsets[tail] += count;
    } else {
        ld->completed_lines[tail] = NULL;
        ld->completed_lengths[tail] = 0;
        ld->completed_offsets[tail] = 0;
        retired = line;
        ld->completed_tail = (tail + 1) % LINE_QUEUE_SIZE;
    }
    spin_unlock(&ld->lock);
    if (retired)
        kfree(retired);
    /* The completed line is bounded by LINE_MAX.  Touch the user page only
     * after releasing the line lock, including on a partial line read. */
    memcpy(buf, staged, count);
    return count;
}

static ssize_t pty_slave_write(struct file *file, const char *buf, size_t len, UNUSED loff_t *off)
{
    pty_pair_t *pair = file->private_data;
    size_t count = 0;
    char staged[1024];

    /* VFS holds the slave inode's i_data_lock across this call, so staged
     * chunks from different writers cannot interleave. */
    while (count < len) {
        size_t chunk = len - count;
        if (chunk > sizeof(staged))
            chunk = sizeof(staged);
        memcpy(staged, buf + count, chunk);
        size_t copied = 0;
        spin_lock(&pair->lock);
        while (copied < chunk) {
            if (!pty_output_put_locked(pair, staged[copied])) {
                if (pair->master_ref == 0)
                    break;
                spin_lock(&pair->wq_s_w.lock);
                spin_unlock(&pair->lock);
                if (sleep_on_interruptible_locked(&pair->wq_s_w))
                    return count + copied ? (ssize_t)(count + copied) :
                                            OS_ERR_INTERRUPTED;
                spin_lock(&pair->lock);
                continue;
            }
            copied++;
        }
        spin_unlock(&pair->lock);
        count += copied;
        if (copied) poll_notify();
        if (copied < chunk)
            break;
    }
    return count;
}

static int pty_slave_release(UNUSED struct inode *inode, struct file *file)
{
    pty_pair_t *pair = file->private_data;
    char *retired[LINE_QUEUE_SIZE];

    spin_lock(&pair->ldisc.lock);
    spin_lock(&pair->lock);
    pair->slave_ref--;
    size_t retired_count;
    if (pair->slave_ref == 0) {
        retired_count = ldisc_flush_input(pair, retired);
        ldisc_default_settings(&pair->ldisc);
        pair->mode_version++;
    } else {
        retired_count = 0;
    }
    retired_count += pty_release_if_unused(pair, retired + retired_count);
    spin_unlock(&pair->lock);
    spin_unlock(&pair->ldisc.lock);
    poll_notify();
    for (size_t i = 0; i < retired_count; i++)
        kfree(retired[i]);
    return 0;
}

static unsigned pty_slave_poll(struct file *file)
{
    pty_pair_t *pair = file->private_data;
    unsigned ready = 0;
    spin_lock(&pair->ldisc.lock);
    bool input = pair->ldisc.raw_overflow || pair->ldisc.queue_overflow ||
                 pair->ldisc.completed_head != pair->ldisc.completed_tail ||
                 pair->m2s_head != pair->m2s_tail;
    spin_lock(&pair->lock);
    bool peer = pair->master_ref != 0;
    if (input || !peer) ready |= OS_POLLIN;
    if (!peer) ready |= OS_POLLHUP;
    else if ((pair->s2m_head + 2) % PTY_BUFSIZE != pair->s2m_tail)
        ready |= OS_POLLOUT;
    spin_unlock(&pair->lock);
    spin_unlock(&pair->ldisc.lock);
    return ready;
}

static struct file_operations pty_slave_fops = {
    .open   = pty_slave_open,
    .read   = pty_slave_read,
    .write  = pty_slave_write,
    .release = pty_slave_release,
    .poll = pty_slave_poll,
};

int pty_getattr(struct file *file, termios_t *settings)
{
    if (!file || file->file_ops != &pty_slave_fops || !settings)
        return -1;
    pty_pair_t *pair = file->private_data;
    spin_lock(&pair->ldisc.lock);
    *settings = pair->ldisc.termios;
    spin_unlock(&pair->ldisc.lock);
    return 0;
}

int pty_setattr(struct file *file, const termios_t *settings)
{
    if (!file || file->file_ops != &pty_slave_fops || !settings ||
        (settings->c_lflag & ~(ICANON | ECHO | ISIG | ECHOE | ECHOK |
                               ECHOCTL | IEXTEN | NOFLSH)) ||
        (settings->c_iflag & ~(ICRNL | INLCR | IGNCR)) ||
        (settings->c_oflag & ~(OPOST | ONLCR)))
        return -1;
    pty_pair_t *pair = file->private_data;
    pcb_t *task = get_current();
    if (task->tty_restore_pair && task->tty_restore_pair != pair)
        pty_restore_task_mode(task);
    spin_lock(&pair->ldisc.lock);
    if (!task->tty_restore_pair) {
        task->tty_restore_pair = pair;
        task->tty_restore_settings = pair->ldisc.termios;
    }
    /* tty_setattr is an immediate mode change, not an input flush.  In
     * particular, osh restores canonical mode after each physical line;
     * clearing m2s here discarded the remaining lines of a pasted command. */
    pair->ldisc.termios = *settings;
    task->tty_restore_version = ++pair->mode_version;
    wake_up_all(&pair->wq_s_r);
    poll_notify();
    spin_unlock(&pair->ldisc.lock);
    return 0;
}

void pty_restore_task_mode(struct pcb *task)
{
    pty_pair_t *pair = task->tty_restore_pair;
    if (!pair)
        return;
    task->tty_restore_pair = NULL;
    spin_lock(&pair->ldisc.lock);
    if (pair->mode_version == task->tty_restore_version) {
        pair->ldisc.termios = task->tty_restore_settings;
        pair->mode_version++;
        wake_up_all(&pair->wq_s_r);
        poll_notify();
    }
    spin_unlock(&pair->ldisc.lock);
}

int pty_getsize(struct file *file, tty_size_t *size)
{
    if (!file || (file->file_ops != &pty_slave_fops &&
                  file->file_ops != &pty_master_fops &&
                  file->file_ops != &pty_clone_fops) || !size)
        return -1;
    pty_pair_t *pair = file->private_data;
    if (!pair)
        return -1;
    int idx = pair->index;
    if (idx < 0 || idx >= PTY_COUNT)
        return -1;
    if (pair->columns && pair->rows) {
        size->columns = pair->columns;
        size->rows = pair->rows;
    } else if (idx >= MAX_TTYS) {
        size->columns = 80;
        size->rows = 25;
    } else {
        screen_get_text_size(&size->columns, &size->rows);
    }
    return 0;
}

int pty_setsize(struct file *file, const tty_size_t *size)
{
    if (!file || (file->file_ops != &pty_slave_fops &&
                  file->file_ops != &pty_master_fops &&
                  file->file_ops != &pty_clone_fops) || !size ||
        !size->columns || !size->rows)
        return -1;
    pty_pair_t *pair = file->private_data;
    if (!pair)
        return -1;
    spin_lock(&pair->lock);
    bool changed = pair->columns != size->columns || pair->rows != size->rows;
    pair->columns = size->columns;
    pair->rows = size->rows;
    int foreground = changed ?
        __atomic_load_n(&pair->foreground_pgid, __ATOMIC_ACQUIRE) : 0;
    spin_unlock(&pair->lock);
    wake_up_all(&pair->wq_s_r);
    if (foreground > 0)
        (void)sys_kill(-foreground, SIGWINCH);
    return 0;
}

int pty_getindex(struct file *file)
{
    if (!file || (file->file_ops != &pty_master_fops &&
                  file->file_ops != &pty_clone_fops) || !file->private_data)
        return -1;
    pty_pair_t *pair = file->private_data;
    return pair->index;
}

int pty_init(void)
{
    if (pty_initialized)
        return -1;
    spin_lock_init(&pty_slots_lock);

    /* Publish the master/slave nodes as one batch. No opener can observe a
     * partial set, and rollback cannot remove a node opened by another task. */
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    int registered = 0;
    for (int i = 0; i < PTY_COUNT; i++) {
        char name[32];
        sprintf(name, "pty_m%d", sizeof(name), i);
        if (devfs_chr_register(name, 0666, &pty_master_fops,
                               (void*)(uintptr_t)i, DENTRY_CHARACTER_DEV, true) != 0)
            goto rollback;
        registered++;

        sprintf(name, "pty_s%d", sizeof(name), i);
        if (devfs_chr_register(name, 0666, &pty_slave_fops,
                               (void*)(uintptr_t)i, DENTRY_CHARACTER_DEV, true) != 0)
            goto rollback;
        registered++;
    }
    if (devfs_chr_register("ptmx", 0666, &pty_clone_fops, NULL,
                           DENTRY_CHARACTER_DEV, true) != 0)
        goto rollback;
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    pty_initialized = true;
    return 0;

rollback:
    while (registered > 0) {
        char name[32];
        registered--;
        sprintf(name, registered & 1 ? "pty_s%d" : "pty_m%d",
                sizeof(name), registered / 2);
        __devfs_unregister_locked(name);
    }
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return -1;
}
