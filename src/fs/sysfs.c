#include "fs/sysfs.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "machine/cpu.h"
#include "lib/string.h"
#include "view/view.h"
#include "lib/timer.h"
#include "uconst.h"

extern GLOBAL_CPU *cpus;
extern MM_MANAGER mm;

typedef struct sysfs_attr {
    char text[64];
    block_device_t *state_device;
    uint8_t cpu_irq_stats;
    uint8_t cpu_id;
} sysfs_attr_t;

static super_block_t *sysfs_sb;
static dentry_t *sysfs_block_dir;
static dentry_t *sysfs_pci_dir;
static uint64_t next_ino = 1;

static int deny_create(UNUSED inode_t *dir, UNUSED dentry_t *dentry,
                       UNUSED int mode) { return -1; }
static int deny_unlink(UNUSED inode_t *dir, UNUSED dentry_t *dentry) { return -1; }
static int deny_rename(UNUSED inode_t *old_dir, UNUSED dentry_t *old_dentry,
                       UNUSED inode_t *new_dir, UNUSED const char *name) { return -1; }
static int deny_setattr(UNUSED inode_t *inode, UNUSED iattr_t *attr) { return -1; }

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
    .setattr = deny_setattr,
    .delete = sysfs_inode_delete,
};

static int sysfs_open(UNUSED inode_t *inode, file_t *file)
{
    return ((file->flags & O_ACCMODE) == O_RDONLY &&
            !(file->flags & (O_TRUNC | O_APPEND))) ? 0 : -1;
}

static ssize_t sysfs_read(file_t *file, char __user *buf, size_t count,
                          int64_t *ppos)
{
    if (!count)
        return 0;
    sysfs_attr_t *attr = file->inode->private_data;
    if (!attr || *ppos < 0)
        return -1;
    uint64_t pos = (uint64_t)*ppos;
    char state_text[2];
    char irq_text[768];
    const char *text = attr->text;
    size_t text_size = file->inode->size;
    if (attr->state_device) {
        block_device_t *dev = attr->state_device;
        if (dev->type == BLOCK_PARTITION)
            dev = ((partition_t *)dev)->parent;
        uint32_t state = __atomic_load_n(&dev->state, __ATOMIC_ACQUIRE);
        if (state > BLOCK_OFFLINE)
            return -1;
        state_text[0] = '0' + state;
        state_text[1] = '\n';
        text = state_text;
    } else if (attr->cpu_irq_stats) {
        if (attr->cpu_id >= cpus->total_num)
            return -1;
        CPU_ITEM *cpu = &cpus->items[attr->cpu_id];
        text_size = sprintf(irq_text,
            "timer %lu\nidle_timer %lu\nkeyboard %lu\nahci %lu\n"
            "net %lu\nipi_sent %lu\nipi_received %lu\nipi_failed %lu\n"
            "io_preemptions %lu\nidle_wakeups %lu\n"
            "ahci_samples %lu\nahci_sample_ticks %lu\n"
            "net_samples %lu\nnet_sample_ticks %lu\n"
            "wakeup_samples %lu\nwakeup_ticks %lu\n"
            "wakeup_max_ticks %lu\nhpet_hz %lu\n",
            sizeof(irq_text),
            __atomic_load_n(&cpu->irq_timer_count, __ATOMIC_RELAXED),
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
            __atomic_load_n(&cpu->io_wakeup_latency_max_ticks,
                            __ATOMIC_RELAXED),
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

static int sysfs_readdir(file_t *file, struct dirent *dirp, unsigned int count)
{
    dentry_t *child;
    uint64_t index = 0;
    list_for_each_entry(child, &file->dentry->child_list, child_list_item) {
        if (index++ != file->pos)
            continue;
        size_t length = strlen(child->name) + 1;
        size_t bytes = sizeof(*dirp) + length;
        if (bytes > count || bytes > VFS_DIRENT_MAX_BYTES)
            return -1;
        _Alignas(struct dirent) char staged[VFS_DIRENT_MAX_BYTES] = {0};
        struct dirent *entry = (void *)staged;
        entry->d_ino = child->inode->ino;
        entry->d_type = S_ISDIR(child->inode->mode) ? DT_DIR : DT_REG;
        entry->d_reclen = (uint16_t)bytes;
        memcpy(entry->d_name, child->name, length);
        memcpy(dirp, entry, bytes);
        file->pos++;
        return 0;
    }
    return -1;
}

static file_operations_t sysfs_dir_ops = {
    .open = sysfs_open,
    .readdir = sysfs_readdir,
};

static file_operations_t sysfs_attr_ops = {
    .open = sysfs_open,
    .read = sysfs_read,
};

static inode_t *sysfs_new_inode(super_block_t *sb, uint32_t mode,
                                sysfs_attr_t *attr, size_t size)
{
    inode_t *inode = kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(*inode));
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

static inode_t *sysfs_read_root_inode(super_block_t *sb)
{
    if (sysfs_sb)
        return NULL;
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
static dentry_t *sysfs_add_locked(dentry_t *parent, const char *name,
                                  uint32_t mode, sysfs_attr_t *attr,
                                  size_t size)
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

static dentry_t *sysfs_add_text_locked(dentry_t *parent, const char *name,
                                       const char *text)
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

static dentry_t *sysfs_add_cpu_irq_locked(dentry_t *parent, uint8_t cpu_id)
{
    sysfs_attr_t *attr = kmalloc(sizeof(*attr));
    if (!attr)
        return NULL;
    memset(attr, 0, sizeof(*attr));
    attr->cpu_irq_stats = 1;
    attr->cpu_id = cpu_id;
    /* Dynamic snapshot: reads end at the current text length. */
    return sysfs_add_locked(parent, "interrupts", S_IFREG | 0444,
                            attr, 768);
}

static dentry_t *sysfs_find_child_locked(dentry_t *parent, const char *name)
{
    dentry_t *child;
    list_for_each_entry(child, &parent->child_list, child_list_item)
        if (strcmp(child->name, name) == 0)
            return child;
    return NULL;
}

static void sysfs_remove_node_locked(dentry_t *node)
{
    list_del_init(&node->child_list_item);
    dentry_delete(node);
    sb_put(sysfs_sb);
}

static void sysfs_remove_dir_locked(dentry_t *dir)
{
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &dir->child_list) {
        dentry_t *child = container_of(pos, dentry_t, child_list_item);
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

static void sysfs_pci_name(char name[8], uint8_t bus, uint8_t slot,
                            uint8_t function)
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
    dentry_t *block = sysfs_add_dir_locked(sysfs_sb->root, "block");
    dentry_t *pci = sysfs_add_dir_locked(sysfs_sb->root, "pci");
    int result = -1;
    if (!cpu || !memory || !block || !pci)
        goto out;
    sysfs_block_dir = block;
    sysfs_pci_dir = pci;
    sysfs_decimal(number, cpus->total_num);
    if (!sysfs_add_text_locked(cpu, "logical_count", number))
        goto out;
    for (uint32_t i = 0; i < cpus->total_num; i++) {
        sysfs_decimal(number, i);
        number[strlen(number) - 1] = '\0';
        dentry_t *cpu_dir = sysfs_add_dir_locked(cpu, number);
        if (!cpu_dir || !sysfs_add_cpu_irq_locked(cpu_dir, i))
            goto out;
    }
    sysfs_decimal(number, mm.boot_usable_pages * 4096);
    if (!sysfs_add_text_locked(memory, "boot_usable_bytes", number))
        goto out;
    result = 0;
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return result;
}

int sysfs_block_register_locked(block_device_t *dev)
{
    if (!dev || !sysfs_block_dir ||
        sysfs_find_child_locked(sysfs_block_dir, dev->name))
        return -1;
    dentry_t *dir = sysfs_add_dir_locked(sysfs_block_dir, dev->name);
    if (!dir)
        return -1;
    char number[32];
    sysfs_decimal(number, dev->block_size);
    if (!sysfs_add_text_locked(dir, "logical_block_bytes", number))
        goto rollback;
    sysfs_decimal(number, dev->total_blocks);
    if (!sysfs_add_text_locked(dir, "blocks", number))
        goto rollback;
    if (dev->type == BLOCK_DISK && dev->bus == BLOCK_BUS_AHCI) {
        if (!sysfs_add_text_locked(dir, "bus", "ahci\n"))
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
    }
    if (!sysfs_add_state_locked(dir, dev))
        goto rollback;
    return 0;
rollback:
    sysfs_remove_dir_locked(dir);
    return -1;
}

int sysfs_block_unregister_locked(block_device_t *dev)
{
    if (!dev || !sysfs_block_dir)
        return -1;
    dentry_t *dir = sysfs_find_child_locked(sysfs_block_dir, dev->name);
    if (!dir)
        return -1;
    sysfs_remove_dir_locked(dir);
    return 0;
}

int sysfs_pci_register(uint8_t bus, uint8_t slot, uint8_t function,
                       uint16_t vendor, uint16_t device, uint32_t class_code)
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
    result = 0;
    goto out;
rollback:
    sysfs_remove_dir_locked(dir);
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return result;
}
