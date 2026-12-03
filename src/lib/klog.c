#include "lib/klog.h"
#include "lib/safelist.h"
#include "lib/irq_event.h"
#include "lib/timer.h"
#include "lib/string.h"
#include "fs/devfs.h"
#include "fs/fcntl.h"
#include "fs/poll.h"
#include "upoll.h"
#include "uconst.h"
#include "const.h"
#include "mm/mm.h"
#include "view/view.h"
#include "machine/cpu.h"
#include "task.h"

#define KLOG_RECORDS 512U
#define KLOG_MESSAGE_BYTES 320U
#define KLOG_SOURCE_BYTES 20U
#define KLOG_LINE_BYTES 448U

typedef struct {
    uint64_t sequence;
    uint64_t time_ns;
    enum klog_level level;
    uint32_t cpu;
    int pid;
    char source[KLOG_SOURCE_BYTES];
    char message[KLOG_MESSAGE_BYTES];
} klog_record_t;

typedef struct {
    spinlock_t lock;
    uint64_t next_sequence;
    size_t pending_length;
    size_t pending_offset;
    char pending[KLOG_LINE_BYTES];
} klog_reader_t;

static spinlock_t klog_lock;
static klog_record_t klog_ring[KLOG_RECORDS];
static uint64_t klog_first_sequence = 1;
static uint64_t klog_next_sequence = 1;
static bool klog_notify_ready;
static irq_event_t klog_read_event;
extern bool multi_core_start;

static const char *klog_level_name(enum klog_level level)
{
    switch (level) {
    case KLOG_DEBUG: return "debug";
    case KLOG_INFO: return "info";
    case KLOG_WARN: return "warn";
    case KLOG_ERROR: return "error";
    case KLOG_CRITICAL: return "critical";
    }
    return "unknown";
}

static void klog_append_record(enum klog_level level, const char *source,
                               const char *message, size_t length,
                               bool emergency)
{
    if (!source || !message)
        return;
    /* Timestamp collection and text cleanup happen outside the ring lock. */
    uint64_t time_ns = emergency ? 0 : hpet_time_ns();
    uint32_t cpu = 0;
    int pid = 0;
    if (!emergency &&
        __atomic_load_n(&multi_core_start, __ATOMIC_ACQUIRE)) {
        cpu = get_logic_cpu_id();
        pcb_t *current = get_current();
        if (current) pid = current->pid;
    }
    char clean[KLOG_MESSAGE_BYTES];
    size_t count = 0;
    while (count + 1 < sizeof(clean) && count < length && message[count]) {
        char ch = message[count];
        clean[count++] = (ch == '\r' || ch == '\n') ? ' ' : ch;
    }
    while (count && clean[count - 1] == ' ')
        count--;
    clean[count] = '\0';

    if (emergency) {
        if (!spin_trylock(&klog_lock))
            return;
    } else {
        spin_lock(&klog_lock);
    }
    uint64_t sequence = klog_next_sequence++;
    if (klog_next_sequence - klog_first_sequence > KLOG_RECORDS)
        klog_first_sequence++;
    klog_record_t *record = &klog_ring[(sequence - 1) % KLOG_RECORDS];
    record->sequence = sequence;
    record->time_ns = time_ns;
    record->level = level;
    record->cpu = cpu;
    record->pid = pid;
    size_t i = 0;
    while (i + 1 < sizeof(record->source) && source[i]) {
        record->source[i] = source[i];
        i++;
    }
    record->source[i] = '\0';
    memcpy(record->message, clean, count + 1);
    spin_unlock(&klog_lock);

    /* Do not wake pollers from an arbitrary caller's IRQ/lock context. */
}

void klog_append(enum klog_level level, const char *source,
                 const char *message, size_t length)
{
    klog_append_record(level, source, message, length, false);
}

void klog_append_emergency(enum klog_level level, const char *source,
                           const char *message, size_t length)
{
    klog_append_record(level, source, message, length, true);
}

void klog_notify_worker(UNUSED void *arg)
{
    uint64_t seen = 0;
    for (;;) {
        (void)sys_sleep_ms(100);
        if (!__atomic_load_n(&klog_notify_ready, __ATOMIC_ACQUIRE))
            continue;
        spin_lock(&klog_lock);
        uint64_t now = klog_next_sequence;
        spin_unlock(&klog_lock);
        if (now != seen) {
            seen = now;
            irq_event_signal(&klog_read_event);
            poll_notify();
        }
    }
}

static int klog_open(UNUSED inode_t *inode, file_t *file)
{
    if ((file->flags & O_ACCMODE) != O_RDONLY)
        return OS_ERR_READ_ONLY;
    klog_reader_t *reader = kmalloc(sizeof(*reader));
    if (!reader)
        return OS_ERR_NO_MEMORY;
    memset(reader, 0, sizeof(*reader));
    spin_lock_init(&reader->lock);
    spin_lock(&klog_lock);
    reader->next_sequence = klog_first_sequence;
    spin_unlock(&klog_lock);
    file->private_data = reader;
    return 0;
}

static int klog_release(UNUSED inode_t *inode, file_t *file)
{
    kfree(file->private_data);
    file->private_data = NULL;
    return 0;
}

static ssize_t klog_read(file_t *file, char *buf, size_t length,
                         UNUSED int64_t *position)
{
    klog_reader_t *reader = file->private_data;
    if (!reader) return OS_ERR_BAD_FD;
    if (!length) return 0;

    for (;;) {
        uint64_t seen = irq_event_sequence(&klog_read_event);
        spin_lock(&reader->lock);
        if (reader->pending_offset == reader->pending_length) {
            klog_record_t record;
            uint64_t missed = 0;
            bool available = false;
            spin_lock(&klog_lock);
            if (reader->next_sequence < klog_first_sequence) {
                missed = klog_first_sequence - reader->next_sequence;
                reader->next_sequence = klog_first_sequence;
            } else if (reader->next_sequence < klog_next_sequence) {
                record = klog_ring[(reader->next_sequence - 1) % KLOG_RECORDS];
                reader->next_sequence++;
                available = true;
            }
            spin_unlock(&klog_lock);
            if (missed) {
                reader->pending_length = sprintf(reader->pending,
                    "[klog] lost %lu records\n", sizeof(reader->pending), missed);
            } else if (available) {
                reader->pending_length = sprintf(reader->pending,
                    "%lu %lu ms %s cpu=%u pid=%d %s: %s\n",
                    sizeof(reader->pending), record.sequence,
                    (uint64_t)(record.time_ns / 1000000ULL),
                    klog_level_name(record.level), record.cpu, record.pid,
                    record.source, record.message);
            } else {
                spin_unlock(&reader->lock);
                if (file->flags & O_NONBLOCK)
                    return OS_ERR_AGAIN;
                if (irq_event_wait_until(&klog_read_event, &seen,
                                         UINT64_MAX) == WAIT_INTERRUPTED)
                    return OS_ERR_INTERRUPTED;
                continue;
            }
            reader->pending_offset = 0;
        }
        size_t remaining = reader->pending_length - reader->pending_offset;
        size_t copied = length < remaining ? length : remaining;
        memcpy(buf, reader->pending + reader->pending_offset, copied);
        reader->pending_offset += copied;
        spin_unlock(&reader->lock);
        return (ssize_t)copied;
    }
}

static unsigned klog_poll(file_t *file)
{
    klog_reader_t *reader = file->private_data;
    if (!reader) return OS_POLLERR;
    spin_lock(&reader->lock);
    bool pending = reader->pending_offset < reader->pending_length;
    spin_lock(&klog_lock);
    bool available = reader->next_sequence < klog_next_sequence;
    spin_unlock(&klog_lock);
    spin_unlock(&reader->lock);
    return pending || available ? OS_POLLIN : 0;
}

static file_operations_t klog_fops = {
    .open = klog_open,
    .release = klog_release,
    .read = klog_read,
    .poll = klog_poll,
};

int klog_dev_init(void)
{
    if (irq_event_init(&klog_read_event) != 0)
        return OS_ERR_NO_MEMORY;
    int result = devfs_chr_register("kmsg", 0444, &klog_fops, NULL,
                                    DENTRY_CHARACTER_DEV, false);
    if (result == 0)
        __atomic_store_n(&klog_notify_ready, true, __ATOMIC_RELEASE);
    return result;
}
