#include "fs/sysfs.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "fs/file_cache.h"
#include "fs/block_cache.h"
#include "machine/cpu.h"
#include "machine/cmos.h"
#include "lib/string.h"
#include "view/view.h"
#include "lib/timer.h"
#include "lib/io.h"
#include "uconst.h"

extern GLOBAL_CPU *cpus;
extern MM_MANAGER mm;

typedef struct sysfs_attr {
    char text[64];
    block_device_t *state_device;
    uint8_t cpu_irq_stats;
    uint8_t cpu_timer_stats;
    uint8_t file_cache_kind;
    uint8_t block_cache_kind;
    uint8_t cpu_id;
    uint8_t memory_free;
    uint8_t clock_kind; /* 1: software wall clock, 2: hardware RTC, 3: RTC sync trigger */
} sysfs_attr_t;

static super_block_t *sysfs_sb;
static dentry_t *sysfs_block_dir;
static dentry_t *sysfs_pci_dir;
static dentry_t *sysfs_usb_controllers_dir;
static dentry_t *sysfs_usb_disks_dir;
static uint64_t next_ino = 1;

static void snapshot_task_name(char *dest, size_t capacity, const char *name)
{
    size_t i = 0;
    if (!name)
        name = "?";
    while (i + 1 < capacity && name[i]) {
        dest[i] = name[i];
        i++;
    }
    dest[i] = '\0';
}

static int deny_create(UNUSED inode_t *dir, UNUSED dentry_t *dentry, UNUSED int mode)
{
    return OS_ERR_READ_ONLY;
}
static int deny_unlink(UNUSED inode_t *dir, UNUSED dentry_t *dentry)
{
    return OS_ERR_READ_ONLY;
}
static int deny_rename(UNUSED inode_t *old_dir, UNUSED dentry_t *old_dentry,
                       UNUSED inode_t *new_dir, UNUSED const char *name)
{
    return OS_ERR_READ_ONLY;
}
static int sysfs_setattr(inode_t *inode, iattr_t *change)
{
    sysfs_attr_t *attr = inode->private_data;
    if (attr &&
        (attr->clock_kind == 3 || attr->file_cache_kind == 1 || attr->file_cache_kind == 2 ||
         attr->file_cache_kind == 11) &&
        change->ia_valid == ATTR_SIZE && change->ia_size == 0)
        return 0; /* Shell output redirection opens with O_TRUNC. */
    return OS_ERR_READ_ONLY;
}

static void sysfs_attr_free(sysfs_attr_t *attr)
{
    if (!attr)
        return;
    if (attr->state_device)
        block_put(attr->state_device);
    kfree(attr);
}

static int sysfs_inode_delete(inode_t *inode)
{
    sysfs_attr_free(inode->private_data);
    return 0;
}

static inode_operations_t sysfs_inode_ops = {
    .lookup = NULL,
    .create = deny_create,
    .unlink = deny_unlink,
    .mkdir = deny_create,
    .rmdir = deny_unlink,
    .rename = deny_rename,
    .setattr = sysfs_setattr,
    .delete = sysfs_inode_delete,
};

static int sysfs_open(inode_t *inode, file_t *file)
{
    sysfs_attr_t *attr = inode->private_data;
    if (attr && attr->clock_kind == 3)
        return (file->flags & O_ACCMODE) == O_WRONLY && !(file->flags & O_APPEND)
                   ? 0
                   : OS_ERR_READ_ONLY;
    if (attr &&
        (attr->file_cache_kind == 1 || attr->file_cache_kind == 2 || attr->file_cache_kind == 11)) {
        int access = file->flags & O_ACCMODE;
        if (access == O_RDONLY)
            return 0;
        return (access == O_WRONLY || access == O_RDWR) && !(file->flags & O_APPEND)
                   ? 0
                   : OS_ERR_READ_ONLY;
    }
    return (file->flags & O_ACCMODE) == O_RDONLY && !(file->flags & (O_TRUNC | O_APPEND))
               ? 0
               : OS_ERR_READ_ONLY;
}

static ssize_t sysfs_read(file_t *file, char *buf, size_t count, int64_t *ppos)
{
    if (!count)
        return 0;
    sysfs_attr_t *attr = file->inode->private_data;
    if (!attr)
        return OS_ERR_BAD_FORMAT;
    if (*ppos < 0)
        return OS_ERR_INVALID;
    uint64_t pos = (uint64_t)*ppos;
    char state_text[2];
    char irq_text[768];
    char timer_text[512];
    char memory_text[32];
    char clock_text[32];
    const char *text = attr->text;
    size_t text_size = file->inode->size;
    if (attr->block_cache_kind) {
        block_cache_stats_t stats;
        block_cache_get_stats(&stats);
        uint64_t value;
        switch (attr->block_cache_kind) {
            case 1:
                value = block_cache_get_mode();
                break;
            case 2:
                value = BLOCK_CACHE_DATA_LIMIT_BYTES;
                break;
            case 3:
                value = BLOCK_CACHE_DIRTY_LIMIT_BYTES;
                break;
            case 4:
                value = stats.bytes;
                break;
            case 5:
                value = stats.dirty_bytes;
                break;
            case 6:
                value = stats.hits;
                break;
            case 7:
                value = stats.misses;
                break;
            case 8:
                value = stats.writeback_blocks;
                break;
            case 9:
                value = stats.writeback_errors;
                break;
            case 10:
                value = stats.writeback_commands;
                break;
            case 11:
                value = stats.read_fill_blocks;
                break;
            case 12:
                value = stats.read_fill_commands;
                break;
            default:
                return OS_ERR_BAD_FORMAT;
        }
        text_size = sprintf(clock_text, "%lu\n", sizeof(clock_text), value);
        text = clock_text;
    } else if (attr->file_cache_kind) {
        uint64_t value = 0;
        uint64_t total = 0, single = 0;
        uint64_t files = 0, hits = 0, misses = 0;
        uint64_t bypass_budget = 0, bypass_large = 0;
        uint64_t load_failures = 0, invalidations = 0;
        file_cache_get_limits(&total, &single);
        file_cache_get_stats(&value, &files, &hits, &misses, &bypass_budget, &bypass_large,
                             &load_failures, &invalidations);
        switch (attr->file_cache_kind) {
            case 1:
                value = total;
                break;
            case 2:
                value = single;
                break;
            case 3: /* value already bytes */
                break;
            case 4:
                value = files;
                break;
            case 5:
                value = hits;
                break;
            case 6:
                value = misses;
                break;
            case 7:
                value = bypass_budget;
                break;
            case 8:
                value = bypass_large;
                break;
            case 9:
                value = load_failures;
                break;
            case 10:
                value = invalidations;
                break;
            case 11:
                value = 0;
                break;
            default:
                return OS_ERR_BAD_FORMAT;
        }
        text_size = sprintf(clock_text, "%lu\n", sizeof(clock_text), value);
        text = clock_text;
    } else if (attr->state_device) {
        block_device_t *dev = attr->state_device;
        if (dev->type == BLOCK_PARTITION)
            dev = ((partition_t *)dev)->parent;
        uint32_t state = __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE);
        if (state > BLOCK_OFFLINE)
            return OS_ERR_BAD_FORMAT;
        state_text[0] = '0' + state;
        state_text[1] = '\n';
        text = state_text;
    } else if (attr->memory_free) {
        text_size =
            sprintf(memory_text, "%lu\n", sizeof(memory_text), mm_free_pages_snapshot() * 4096);
        text = memory_text;
    } else if (attr->clock_kind) {
        uint64_t seconds;
        if (attr->clock_kind == 2) {
            if (cmos_read_epoch_seconds(&seconds))
                return OS_ERR_IO;
        } else {
            seconds = get_time();
        }
        text_size = sprintf(clock_text, "%lu\n", sizeof(clock_text), seconds);
        text = clock_text;
    } else if (attr->cpu_timer_stats) {
        if (attr->cpu_id >= cpus->total_num)
            return OS_ERR_BAD_FORMAT;
        CPU_ITEM *cpu = &cpus->items[attr->cpu_id];
        uint64_t now = hpet_time_ns();
        uint64_t armed = __atomic_load_n(&cpu->armed_deadline_ns, __ATOMIC_ACQUIRE);
        int head_type = -1;
        uint64_t head_deadline = 0, head_period = 0;
        int head_pid = 0;
        char head_name[32] = "-";
        spin_lock(&cpu->timer_list.lock);
        if (cpu->timer_list.list.next != &cpu->timer_list.list) {
            timer_t *head = container_of(cpu->timer_list.list.next, timer_t, list_item);
            head_type = (int)head->timer_type;
            head_deadline = head->deadline_ns;
            head_period = head->period_ns;
            if (head->task) {
                head_pid = head->task->pid;
                snapshot_task_name(head_name, sizeof(head_name), head->task->name);
            }
        }
        spin_unlock(&cpu->timer_list.lock);
        int current_pid = 0, current_state = -1;
        char current_name[32] = "?";
        /* The scheduler changes now_running under ready_list.lock.  Copy
         * the fields before an exiting task can be switched out and freed. */
        spin_lock(&cpu->ready_list.lock);
        pcb_t *current = cpu->now_running;
        if (current) {
            current_pid = current->pid;
            current_state = (int)current->state;
            snapshot_task_name(current_name, sizeof(current_name), current->name);
        }
        spin_unlock(&cpu->ready_list.lock);
        text_size = sprintf(timer_text,
                            "now_ns %lu\narmed_deadline_ns %lu\narmed_remaining_ns %ld\n"
                            "head_type %d\nhead_deadline_ns %lu\nhead_remaining_ns %ld\n"
                            "head_period_ns %lu\nhead_task_pid %d\nhead_task_name %s\n"
                            "current_pid %d\ncurrent_state %d\ncurrent_name %s\n"
                            "type0 %lu\ntype1 %lu\ntype2 %lu\ntype3 %lu\n"
                            "type4 %lu\ntype5 %lu\ntype6 %lu\ntype7 %lu\n"
                            "early %lu\ntsc_hz %lu\n"
                            "load_pull_count %lu\nload_pull_tasks %lu\n",
                            sizeof(timer_text), now, armed, (long)(armed >= now ? armed - now : 0),
                            head_type, head_deadline,
                            (long)(head_deadline >= now ? head_deadline - now : 0), head_period,
                            head_pid, head_name, current_pid, current_state, current_name,
                            __atomic_load_n(&cpu->timer_type_count[0], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[1], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[2], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[3], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[4], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[5], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[6], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_type_count[7], __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->timer_early_count, __ATOMIC_RELAXED), cpu->tsc_hz,
                            __atomic_load_n(&cpu->load_pull_count, __ATOMIC_RELAXED),
                            __atomic_load_n(&cpu->load_pull_tasks, __ATOMIC_RELAXED));
        text = timer_text;
    } else if (attr->cpu_irq_stats) {
        if (attr->cpu_id >= cpus->total_num)
            return OS_ERR_BAD_FORMAT;
        CPU_ITEM *cpu = &cpus->items[attr->cpu_id];
        text_size =
            sprintf(irq_text,
                    "timer %lu\nidle_timer %lu\nkeyboard %lu\nahci %lu\n"
                    "net %lu\nipi_sent %lu\nipi_received %lu\nipi_failed %lu\n"
                    "io_preemptions %lu\nidle_wakeups %lu\n"
                    "ahci_samples %lu\nahci_sample_ticks %lu\n"
                    "net_samples %lu\nnet_sample_ticks %lu\n"
                    "wakeup_samples %lu\nwakeup_ticks %lu\n"
                    "wakeup_max_ticks %lu\nhpet_hz %lu\n",
                    sizeof(irq_text), __atomic_load_n(&cpu->irq_timer_count, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_idle_ticks, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_keyboard_count, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_ahci_count, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_net_count, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->resched_ipi_sent, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->resched_ipi_received, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->resched_ipi_failed, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->io_preemptions, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->idle_wakeups, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_ahci_samples, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_ahci_sample_ticks, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_net_samples, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->irq_net_sample_ticks, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->io_wakeup_samples, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->io_wakeup_latency_ticks, __ATOMIC_RELAXED),
                    __atomic_load_n(&cpu->io_wakeup_latency_max_ticks, __ATOMIC_RELAXED),
                    hpet_counter_frequency_hz());
        text = irq_text;
    }
    if (pos >= text_size)
        return 0;
    size_t remaining = text_size - pos;
    if (count < remaining)
        remaining = count;
    memcpy(buf, text + pos, remaining);
    *ppos += remaining;
    return remaining;
}

static ssize_t sysfs_write(file_t *file, const char __user *buf, size_t count, int64_t *ppos)
{
    sysfs_attr_t *attr = file->inode->private_data;
    if (attr && (attr->file_cache_kind == 1 || attr->file_cache_kind == 2)) {
        uint64_t value = 0;
        size_t used = 0;
        while (used < count && buf[used] != '\n') {
            if (buf[used] < '0' || buf[used] > '9')
                return OS_ERR_INVALID;
            if (value > (UINT64_MAX - 9) / 10)
                return OS_ERR_INVALID;
            value = value * 10 + (uint64_t)(buf[used] - '0');
            used++;
        }
        if (!used)
            return OS_ERR_INVALID;
        uint64_t total, single;
        file_cache_get_limits(&total, &single);
        if (attr->file_cache_kind == 1)
            total = value;
        else
            single = value;
        int result = file_cache_set_limits(total, single);
        if (result)
            return result;
        *ppos += count;
        return count;
    }
    if (attr && attr->file_cache_kind == 11) {
        uint64_t value = 0;
        size_t used = 0;
        while (used < count && buf[used] != '\n') {
            if (buf[used] < '0' || buf[used] > '9')
                return OS_ERR_INVALID;
            value = value * 10 + (uint64_t)(buf[used] - '0');
            used++;
        }
        if (!used)
            return OS_ERR_INVALID;
        if (value)
            file_cache_invalidate_all();
        *ppos += count;
        return count;
    }
    if (!attr || attr->clock_kind != 3)
        return OS_ERR_READ_ONLY;
    /* The shell's echo writes the value and trailing newline separately. */
    if (*ppos == 1 && count == 1 && buf[0] == '\n') {
        *ppos = 2;
        return 1;
    }
    if (*ppos != 0 || (count != 1 && count != 2) || buf[0] != '1' || (count == 2 && buf[1] != '\n'))
        return OS_ERR_INVALID;
    int result = cmos_write_epoch_seconds(get_time());
    if (result == -2)
        return OS_ERR_INVALID;
    if (result)
        return OS_ERR_IO;
    *ppos += count;
    return count;
}

static int sysfs_readdir(file_t *file, struct dirent *dirp, unsigned int count)
{
    dentry_t *child;
    uint64_t cursor = (uint64_t)file->pos;
    list_for_each_entry(child, &file->dentry->children, sibling_link)
    {
        if (child->inode->ino < cursor)
            continue;
        size_t length = strlen(child->name) + 1;
        size_t bytes = sizeof(*dirp) + length;
        if (bytes > count || bytes > VFS_DIRENT_MAX_BYTES)
            return OS_ERR_INVALID;
        _Alignas(struct dirent) char staged[VFS_DIRENT_MAX_BYTES] = {0};
        struct dirent *entry = (void *)staged;
        entry->d_ino = child->inode->ino;
        entry->d_type = S_ISDIR(child->inode->mode) ? DT_DIR : DT_REG;
        entry->d_reclen = (uint16_t)bytes;
        memcpy(entry->d_name, child->name, length);
        memcpy(dirp, entry, bytes);
        file->pos = child->inode->ino + 1;
        return bytes;
    }
    return 0;
}

static file_operations_t sysfs_dir_ops = {
    .open = sysfs_open,
    .readdir = sysfs_readdir,
};

static file_operations_t sysfs_attr_ops = {
    .open = sysfs_open,
    .read = sysfs_read,
    .write = sysfs_write,
};

static inode_t *sysfs_new_inode(super_block_t *sb, uint32_t mode, sysfs_attr_t *attr, size_t size)
{
    inode_t *inode = kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(*inode));
    inode->data_cache = NULL;
    inode->ino = __sync_fetch_and_add(&next_ino, 1);
    inode->mode = mode;
    inode->size = size;
    inode->sb = sb;
    inode->private_data = attr;
    inode->inode_ops = &sysfs_inode_ops;
    inode->default_file_ops = S_ISDIR(mode) ? &sysfs_dir_ops : &sysfs_attr_ops;
    atomic_set(&inode->refcount, 1);
    atomic_set(&inode->link_count, 1);
    rwlock_init(&inode->i_meta_lock);
    mutex_init(&inode->i_data_lock);
    INIT_LIST_HEAD(&inode->lru_node);
    return inode;
}

static inode_t *sysfs_read_root_inode(super_block_t *sb, int *error)
{
    if (sysfs_sb) {
        *error = OS_ERR_BUSY;
        return NULL;
    }
    *error = OS_ERR_NO_MEMORY;
    inode_t *root = sysfs_new_inode(sb, S_IFDIR | 0555, NULL, 0);
    if (root)
        sysfs_sb = sb;
    return root;
}

static void sysfs_put_super(super_block_t *sb)
{
    if (sysfs_sb == sb)
        sysfs_sb = NULL;
}

struct super_operations sysfs_super_ops = {
    .read_root_inode = sysfs_read_root_inode,
    .put_super = sysfs_put_super,
};

/* Called with namespace_lock held for writing. The returned dentry keeps its
 * registration reference, and also keeps the sysfs mount busy. */
static dentry_t *sysfs_add_locked(dentry_t *parent, const char *name, uint32_t mode,
                                  sysfs_attr_t *attr, size_t size)
{
    inode_t *inode = sysfs_new_inode(sysfs_sb, mode, attr, size);
    if (!inode) {
        sysfs_attr_free(attr);
        return NULL;
    }
    dentry_t *node = dentry_create(name, inode);
    inode_put(inode);
    if (!node)
        return NULL;
    node->in_mnt = sysfs_sb;
    dentry_set_parent(parent, node);
    sb_get(sysfs_sb);
    return node;
}

static dentry_t *sysfs_add_dir_locked(dentry_t *parent, const char *name)
{
    return sysfs_add_locked(parent, name, S_IFDIR | 0555, NULL, 0);
}

static dentry_t *sysfs_add_text_locked(dentry_t *parent, const char *name, const char *text)
{
    size_t length = strlen(text);
    if (length >= sizeof(((sysfs_attr_t *)0)->text))
        return NULL;
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    memcpy(attr->text, text, length + 1);
    return sysfs_add_locked(parent, name, S_IFREG | 0444, attr, length);
}

static dentry_t *sysfs_add_state_locked(dentry_t *parent, block_device_t *dev)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    block_get(dev);
    attr->state_device = dev;
    return sysfs_add_locked(parent, "state", S_IFREG | 0444, attr, 2);
}

static dentry_t *sysfs_add_cpu_timer_locked(dentry_t *parent, uint8_t cpu_id)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->cpu_timer_stats = 1;
    attr->cpu_id = cpu_id;
    return sysfs_add_locked(parent, "timer", S_IFREG | 0444, attr, 512);
}

static dentry_t *sysfs_add_file_cache_locked(dentry_t *parent, const char *name, uint8_t kind)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->file_cache_kind = kind;
    return sysfs_add_locked(parent, name, S_IFREG | (kind == 1 || kind == 2 ? 0644 : 0444), attr,
                            32);
}

static dentry_t *sysfs_add_block_cache_locked(dentry_t *parent, const char *name, uint8_t kind)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->block_cache_kind = kind;
    return sysfs_add_locked(parent, name, S_IFREG | 0444, attr, 32);
}

static dentry_t *sysfs_add_cpu_irq_locked(dentry_t *parent, uint8_t cpu_id)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->cpu_irq_stats = 1;
    attr->cpu_id = cpu_id;
    /* Dynamic snapshot: reads end at the current text length. */
    return sysfs_add_locked(parent, "interrupts", S_IFREG | 0444, attr, 768);
}

static dentry_t *sysfs_add_memory_free_locked(dentry_t *parent)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->memory_free = 1;
    /* Dynamic attributes have no stable fstat size; read computes EOF. */
    return sysfs_add_locked(parent, "free_bytes", S_IFREG | 0444, attr, 0);
}

static dentry_t *sysfs_add_clock_locked(dentry_t *parent, const char *name, uint8_t kind)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->clock_kind = kind;
    return sysfs_add_locked(parent, name, S_IFREG | (kind == 3 ? 0200 : 0444), attr, 0);
}

static void sysfs_cpu_identity(char vendor[16], char brand[52], uint32_t *family, uint32_t *model,
                               uint32_t *stepping)
{
    uint64_t a, b, c, d;
    cpuid(0, &a, &b, &c, &d);
    uint32_t ebx = (uint32_t)b, edx = (uint32_t)d, ecx = (uint32_t)c;
    memcpy(vendor, &ebx, 4);
    memcpy(vendor + 4, &edx, 4);
    memcpy(vendor + 8, &ecx, 4);
    vendor[12] = 0;
    cpuid(1, &a, &b, &c, &d);
    uint32_t signature = (uint32_t)a;
    uint32_t base_family = (signature >> 8) & 15;
    uint32_t base_model = (signature >> 4) & 15;
    *family = base_family == 15 ? base_family + ((signature >> 20) & 255) : base_family;
    *model = base_family == 6 || base_family == 15 ? base_model + (((signature >> 16) & 15) << 4)
                                                   : base_model;
    *stepping = signature & 15;
    brand[0] = 0;
    cpuid(0x80000000, &a, &b, &c, &d);
    if ((uint32_t)a < 0x80000004)
        return;
    for (uint32_t leaf = 0x80000002; leaf <= 0x80000004; leaf++) {
        cpuid(leaf, &a, &b, &c, &d);
        uint32_t words[4] = {(uint32_t)a, (uint32_t)b, (uint32_t)c, (uint32_t)d};
        memcpy(brand + (leaf - 0x80000002) * 16, words, 16);
    }
    brand[48] = 0;
    unsigned start = 0, end = 0;
    while (end < 48 && brand[end])
        end++;
    while (start < end && brand[start] == ' ')
        start++;
    while (end > start && brand[end - 1] == ' ')
        end--;
    for (unsigned i = 0; i < end - start; i++) {
        char ch = brand[start + i];
        brand[i] = ch >= 32 && ch <= 126 ? ch : '?';
    }
    brand[end - start] = 0;
}

static dentry_t *sysfs_find_child_locked(dentry_t *parent, const char *name)
{
    dentry_t *child;
    list_for_each_entry(child, &parent->children,
                        sibling_link) if (strcmp(child->name, name) == 0) return child;
    return NULL;
}

static void sysfs_remove_node_locked(dentry_t *node)
{
    list_del_init(&node->sibling_link);
    dentry_delete(node);
    sb_put(sysfs_sb);
}

static void sysfs_remove_dir_locked(dentry_t *dir)
{
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &dir->children)
    {
        dentry_t *child = container_of(pos, dentry_t, sibling_link);
        sysfs_remove_node_locked(child);
    }
    sysfs_remove_node_locked(dir);
}

static void sysfs_decimal(char text[32], uint64_t value)
{
    char reversed[20];
    size_t digits = 0;
    do {
        reversed[digits++] = '0' + value % 10;
        value /= 10;
    } while (value);
    for (size_t i = 0; i < digits; i++)
        text[i] = reversed[digits - i - 1];
    text[digits] = '\n';
    text[digits + 1] = '\0';
}

static void sysfs_hex(char text[32], uint32_t value, unsigned digits)
{
    static const char hex[] = "0123456789abcdef";
    text[0] = '0';
    text[1] = 'x';
    for (unsigned i = 0; i < digits; i++)
        text[i + 2] = hex[(value >> (4 * (digits - i - 1))) & 15];
    text[digits + 2] = '\n';
    text[digits + 3] = '\0';
}

static void sysfs_pci_name(char name[8], uint8_t bus, uint8_t slot, uint8_t function)
{
    static const char hex[] = "0123456789abcdef";
    name[0] = hex[bus >> 4];
    name[1] = hex[bus & 15];
    name[2] = ':';
    name[3] = hex[slot >> 4];
    name[4] = hex[slot & 15];
    name[5] = '.';
    name[6] = hex[function & 7];
    name[7] = '\0';
}

int sysfs_populate_boot_info(void)
{
    if (!sysfs_sb || !sysfs_sb->root || !cpus)
        return -1;
    char number[32];
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    dentry_t *cpu = sysfs_add_dir_locked(sysfs_sb->root, "cpu");
    dentry_t *memory = sysfs_add_dir_locked(sysfs_sb->root, "memory");
    dentry_t *clock = sysfs_add_dir_locked(sysfs_sb->root, "time");
    dentry_t *block = sysfs_add_dir_locked(sysfs_sb->root, "block");
    dentry_t *pci = sysfs_add_dir_locked(sysfs_sb->root, "pci");
    dentry_t *usb = sysfs_add_dir_locked(sysfs_sb->root, "usb");
    dentry_t *file_cache = sysfs_add_dir_locked(sysfs_sb->root, "file_cache");
    dentry_t *block_cache = sysfs_add_dir_locked(sysfs_sb->root, "block_cache");
    (void)sysfs_add_text_locked(sysfs_sb->root, "build", __DATE__ " " __TIME__ "\n");
    int result = -1;
    if (!cpu || !memory || !clock || !block || !pci || !usb || !block_cache)
        goto out;
    if (!sysfs_add_block_cache_locked(block_cache, "mode", 1) ||
        !sysfs_add_block_cache_locked(block_cache, "limit_bytes", 2) ||
        !sysfs_add_block_cache_locked(block_cache, "dirty_limit_bytes", 3) ||
        !sysfs_add_block_cache_locked(block_cache, "bytes", 4) ||
        !sysfs_add_block_cache_locked(block_cache, "dirty_bytes", 5) ||
        !sysfs_add_block_cache_locked(block_cache, "hits", 6) ||
        !sysfs_add_block_cache_locked(block_cache, "misses", 7) ||
        !sysfs_add_block_cache_locked(block_cache, "writeback_blocks", 8) ||
        !sysfs_add_block_cache_locked(block_cache, "writeback_errors", 9) ||
        !sysfs_add_block_cache_locked(block_cache, "writeback_commands", 10) ||
        !sysfs_add_block_cache_locked(block_cache, "read_fill_blocks", 11) ||
        !sysfs_add_block_cache_locked(block_cache, "read_fill_commands", 12))
        goto out;
    if (!sysfs_add_clock_locked(clock, "wall_seconds", 1) ||
        !sysfs_add_clock_locked(clock, "rtc_seconds", 2) ||
        !sysfs_add_clock_locked(clock, "rtc_sync", 3))
        goto out;
    if (!file_cache || !sysfs_add_file_cache_locked(file_cache, "limit_bytes", 1) ||
        !sysfs_add_file_cache_locked(file_cache, "single_file_limit_bytes", 2) ||
        !sysfs_add_file_cache_locked(file_cache, "bytes", 3) ||
        !sysfs_add_file_cache_locked(file_cache, "files", 4) ||
        !sysfs_add_file_cache_locked(file_cache, "hits", 5) ||
        !sysfs_add_file_cache_locked(file_cache, "misses", 6) ||
        !sysfs_add_file_cache_locked(file_cache, "bypass_budget", 7) ||
        !sysfs_add_file_cache_locked(file_cache, "bypass_large", 8) ||
        !sysfs_add_file_cache_locked(file_cache, "load_failures", 9) ||
        !sysfs_add_file_cache_locked(file_cache, "invalidations", 10) ||
        !sysfs_add_file_cache_locked(file_cache, "clear", 11))
        goto out;
    sysfs_block_dir = block;
    sysfs_pci_dir = pci;
    sysfs_usb_controllers_dir = sysfs_add_dir_locked(usb, "controllers");
    sysfs_usb_disks_dir = sysfs_add_dir_locked(usb, "disks");
    if (!sysfs_usb_controllers_dir || !sysfs_usb_disks_dir)
        goto out;
    sysfs_decimal(number, cpus->total_num);
    if (!sysfs_add_text_locked(cpu, "logical_count", number))
        goto out;
    char vendor[16], brand[52], line[64];
    uint32_t family, model, stepping;
    sysfs_cpu_identity(vendor, brand, &family, &model, &stepping);
    sprintf(line, "%s\n", sizeof(line), vendor);
    if (!sysfs_add_text_locked(cpu, "vendor", line))
        goto out;
    if (brand[0]) {
        sprintf(line, "%s\n", sizeof(line), brand);
        if (!sysfs_add_text_locked(cpu, "model_name", line))
            goto out;
    }
    sysfs_decimal(number, family);
    if (!sysfs_add_text_locked(cpu, "family", number))
        goto out;
    sysfs_decimal(number, model);
    if (!sysfs_add_text_locked(cpu, "model", number))
        goto out;
    sysfs_decimal(number, stepping);
    if (!sysfs_add_text_locked(cpu, "stepping", number))
        goto out;
    uint64_t a, b, c, d;
    cpuid(1, &a, &b, &c, &d);
    sysfs_decimal(number, !!(c & (1ULL << 30)));
    if (!sysfs_add_text_locked(cpu, "rdrand", number))
        goto out;
    cpuid(0, &a, &b, &c, &d);
    if (a >= 7) {
        cpuid(7, &a, &b, &c, &d);
        sysfs_decimal(number, !!(b & (1ULL << 18)));
    } else {
        sysfs_decimal(number, 0);
    }
    if (!sysfs_add_text_locked(cpu, "rdseed", number))
        goto out;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        sysfs_decimal(number, i);
        number[strlen(number) - 1] = '\0';
        dentry_t *cpu_dir = sysfs_add_dir_locked(cpu, number);
        if (!cpu_dir || !sysfs_add_cpu_irq_locked(cpu_dir, i) ||
            !sysfs_add_cpu_timer_locked(cpu_dir, i))
            goto out;
        sysfs_decimal(number, cpus->physic_apic_id[i]);
        if (!sysfs_add_text_locked(cpu_dir, "apic_id", number))
            goto out;
    }
    sysfs_decimal(number, mm.boot_usable_pages * 4096);
    if (!sysfs_add_text_locked(memory, "boot_usable_bytes", number))
        goto out;
    if (!sysfs_add_text_locked(memory, "total_bytes", number) ||
        !sysfs_add_memory_free_locked(memory))
        goto out;
    result = 0;
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return result;
}

int sysfs_block_register_locked(block_device_t *dev)
{
    if (!dev)
        return OS_ERR_INVALID;
    if (!sysfs_block_dir)
        return OS_ERR_UNAVAILABLE;
    if (sysfs_find_child_locked(sysfs_block_dir, dev->name))
        return OS_ERR_EXISTS;
    dentry_t *dir = sysfs_add_dir_locked(sysfs_block_dir, dev->name);
    if (!dir)
        return OS_ERR_NO_MEMORY;
    int error = OS_ERR_NO_MEMORY;
    char number[32];
    char controller[9];
    sysfs_decimal(number, dev->block_size);
    if (!sysfs_add_text_locked(dir, "logical_block_bytes", number))
        goto rollback;
    sysfs_decimal(number, dev->total_blocks);
    if (!sysfs_add_text_locked(dir, "blocks", number))
        goto rollback;
    if (dev->type == BLOCK_DISK && dev->bus != BLOCK_BUS_UNKNOWN) {
        if (!sysfs_add_text_locked(dir, "bus", dev->bus == BLOCK_BUS_AHCI ? "ahci\n" : "usb\n"))
            goto rollback;
        sysfs_pci_name(controller, dev->pci_address >> 16, (dev->pci_address >> 11) & 31,
                       (dev->pci_address >> 8) & 7);
        controller[7] = '\n';
        controller[8] = 0;
        if (!sysfs_add_text_locked(dir, "controller", controller))
            goto rollback;
        sysfs_decimal(number, dev->controller_port);
        if (!sysfs_add_text_locked(dir, "port", number))
            goto rollback;
        if (dev->model[0]) {
            char model[sizeof(dev->model) + 2];
            size_t length = strlen(dev->model);
            memcpy(model, dev->model, length);
            model[length++] = '\n';
            model[length] = 0;
            if (!sysfs_add_text_locked(dir, "model", model))
                goto rollback;
        }
        if (dev->link_kbps) {
            sysfs_decimal(number, dev->link_kbps);
            if (!sysfs_add_text_locked(dir, "link_kbps", number))
                goto rollback;
        }
        if (dev->serial[0]) {
            char serial[sizeof(dev->serial) + 2];
            sprintf(serial, "%s\n", sizeof(serial), dev->serial);
            if (!sysfs_add_text_locked(dir, "serial", serial))
                goto rollback;
        }
        if (dev->firmware[0]) {
            char firmware[sizeof(dev->firmware) + 2];
            sprintf(firmware, "%s\n", sizeof(firmware), dev->firmware);
            if (!sysfs_add_text_locked(dir, "firmware", firmware))
                goto rollback;
        }
        if (dev->bus == BLOCK_BUS_USB) {
            sysfs_hex(number, dev->vendor_id, 4);
            if (!sysfs_add_text_locked(dir, "vendor_id", number))
                goto rollback;
            sysfs_hex(number, dev->product_id, 4);
            if (!sysfs_add_text_locked(dir, "product_id", number))
                goto rollback;
            if (dev->usb_speed_kbps) {
                sysfs_decimal(number, dev->usb_speed_kbps);
                if (!sysfs_add_text_locked(dir, "speed_kbps", number))
                    goto rollback;
            }
        }
    }
    if (!sysfs_add_state_locked(dir, dev))
        goto rollback;
    if (dev->type == BLOCK_DISK && dev->bus == BLOCK_BUS_USB) {
        if (!sysfs_usb_disks_dir || sysfs_find_child_locked(sysfs_usb_disks_dir, dev->name)) {
            error = !sysfs_usb_disks_dir ? OS_ERR_UNAVAILABLE : OS_ERR_EXISTS;
            goto rollback;
        }
        dentry_t *usb = sysfs_add_dir_locked(sysfs_usb_disks_dir, dev->name);
        if (!usb)
            goto rollback;
        sysfs_hex(number, dev->vendor_id, 4);
        if (!sysfs_add_text_locked(usb, "vendor_id", number))
            goto usb_rollback;
        sysfs_hex(number, dev->product_id, 4);
        if (!sysfs_add_text_locked(usb, "product_id", number))
            goto usb_rollback;
        sysfs_decimal(number, dev->usb_speed_kbps);
        if (!sysfs_add_text_locked(usb, "speed_kbps", number))
            goto usb_rollback;
        if (!sysfs_add_text_locked(usb, "type", "storage\n"))
            goto usb_rollback;
        if (!sysfs_add_text_locked(usb, "controller", controller))
            goto usb_rollback;
        sysfs_decimal(number, dev->controller_port);
        if (!sysfs_add_text_locked(usb, "root_port", number))
            goto usb_rollback;
    }
    return 0;
usb_rollback:
    sysfs_remove_dir_locked(sysfs_find_child_locked(sysfs_usb_disks_dir, dev->name));
rollback:
    sysfs_remove_dir_locked(dir);
    return error;
}

int sysfs_block_unregister_locked(block_device_t *dev)
{
    if (!dev || !sysfs_block_dir)
        return -1;
    dentry_t *dir = sysfs_find_child_locked(sysfs_block_dir, dev->name);
    if (!dir)
        return -1;
    if (dev->type == BLOCK_DISK && dev->bus == BLOCK_BUS_USB && sysfs_usb_disks_dir) {
        dentry_t *usb = sysfs_find_child_locked(sysfs_usb_disks_dir, dev->name);
        if (usb)
            sysfs_remove_dir_locked(usb);
    }
    sysfs_remove_dir_locked(dir);
    return 0;
}

int sysfs_pci_register(uint8_t bus, uint8_t slot, uint8_t function, uint16_t vendor,
                       uint16_t device, uint32_t class_code, uint8_t revision,
                       uint16_t subsystem_vendor, uint16_t subsystem_device, bool has_subsystem)
{
    if (!sysfs_pci_dir || slot >= 32 || function >= 8)
        return -1;
    char name[8];
    char value[32];
    sysfs_pci_name(name, bus, slot, function);
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    int result = -1;
    if (sysfs_find_child_locked(sysfs_pci_dir, name))
        goto out;
    dentry_t *dir = sysfs_add_dir_locked(sysfs_pci_dir, name);
    if (!dir)
        goto out;
    sysfs_hex(value, vendor, 4);
    if (!sysfs_add_text_locked(dir, "vendor", value))
        goto rollback;
    sysfs_hex(value, device, 4);
    if (!sysfs_add_text_locked(dir, "device", value))
        goto rollback;
    sysfs_hex(value, class_code & 0xffffff, 6);
    if (!sysfs_add_text_locked(dir, "class", value))
        goto rollback;
    sysfs_hex(value, revision, 2);
    if (!sysfs_add_text_locked(dir, "revision", value))
        goto rollback;
    if (has_subsystem) {
        sysfs_hex(value, subsystem_vendor, 4);
        if (!sysfs_add_text_locked(dir, "subsystem_vendor", value))
            goto rollback;
        sysfs_hex(value, subsystem_device, 4);
        if (!sysfs_add_text_locked(dir, "subsystem_device", value))
            goto rollback;
    }
    if ((class_code >> 16) == 0x0c && ((class_code >> 8) & 0xff) == 0x03 &&
        sysfs_usb_controllers_dir) {
        dentry_t *usb = sysfs_add_dir_locked(sysfs_usb_controllers_dir, name);
        if (!usb)
            goto rollback;
        const char *interface = "unknown\n";
        switch (class_code & 0xff) {
            case 0x00:
                interface = "uhci\n";
                break;
            case 0x10:
                interface = "ohci\n";
                break;
            case 0x20:
                interface = "ehci\n";
                break;
            case 0x30:
                interface = "xhci\n";
                break;
        }
        if (!sysfs_add_text_locked(usb, "interface", interface)) {
            sysfs_remove_dir_locked(usb);
            goto rollback;
        }
    }
    result = 0;
    goto out;
rollback:
    sysfs_remove_dir_locked(dir);
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return result;
}
