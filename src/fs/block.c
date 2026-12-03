#include "mm/mm.h"
#include "fs/block.h"
#include "fs/devfs.h"
#include "fs/sysfs.h"
#include "fs/fcntl.h"
#include "fs/fs.h"
#include "fs/ext2.h"
#include "fs/block_cache.h"
#include "fs/file_cache.h"
#include "lib/string.h"
#include "view/view.h"
#include "lib/io.h"
#include "const.h"
#include "task.h"

static block_manager_t block_mgr;
extern vfs_manager_t vfs_mgr;

static int block_file_open(UNUSED struct inode *inode, UNUSED struct file *file);
static int block_file_release(UNUSED struct inode *inode, UNUSED struct file *file);
/* Byte-stream file I/O is the POSIX layer above the sector/LBA block core. */
#define BLOCK_BOUNCE_MAX (1024U * 1024U)

/* Caller holds the physical disk's write_gate, shared or exclusive. */
static int partition_write_locked(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf);

static block_device_t *block_file_device(struct file *file)
{
    if (!file || !file->inode || !file->inode->private_data)
        return NULL;
    return file->inode->private_data;
}

static uint64_t block_file_bytes(block_device_t *dev)
{
    return dev->total_blocks * dev->block_size;
}

static ssize_t block_file_read(struct file *file, char *buf, size_t len, int64_t *ppos)
{
    if (!ppos || *ppos < 0 || len > UINT32_MAX || len > (uint64_t)(INT64_MAX - *ppos))
        return OS_ERR_INVALID;
    block_device_t *dev = block_file_device(file);
    if (!dev || !dev->block_size || (!buf && len))
        return OS_ERR_INVALID;
    if (!len)
        return 0;

    uint64_t off = (uint64_t)*ppos;
    uint64_t total = block_file_bytes(dev);
    if (off >= total)
        return 0;
    if (len > total - off)
        len = (size_t)(total - off);
    if (!len)
        return 0;

    uint64_t bs = dev->block_size;
    uint64_t end = off + len;
    ssize_t result = 0;

    if ((off % bs) == 0 && (len % bs) == 0) {
        uint64_t count = len / bs;
        if (count > UINT32_MAX)
            return OS_ERR_TOO_LARGE;
        result = partition_read(dev, off / bs, (uint32_t)count, buf);
    } else {
        uint64_t start = off - (off % bs);
        uint64_t round_end = end + ((bs - (end % bs)) % bs);
        uint64_t span = round_end - start;
        if (round_end < end || span / bs > UINT32_MAX)
            return OS_ERR_TOO_LARGE;

        if (span <= BLOCK_BOUNCE_MAX) {
            uint8_t *bounce = kmalloc((size_t)span);
            if (!bounce)
                return OS_ERR_NO_MEMORY;
            result = partition_read(dev, start / bs, (uint32_t)(span / bs), bounce);
            if (result == 0)
                memcpy(buf, bounce + (off - start), len);
            kfree(bounce);
        } else {
            /* Large unaligned request: only boundary sectors need a bounce. */
            uint64_t pos = off;
            size_t left = len;
            size_t first = bs - (off % bs);
            if (first > left)
                first = left;
            uint8_t *boundary = NULL;
            if (first != bs) {
                boundary = kmalloc((size_t)bs);
                if (!boundary)
                    return OS_ERR_NO_MEMORY;
                result = partition_read(dev, pos / bs, 1, boundary);
                if (result)
                    goto large_out;
                memcpy(buf, boundary + (pos % bs), first);
                pos += first;
                left -= first;
            }
            while (left) {
                uint64_t current_lba = pos / bs;
                size_t aligned = left / bs;
                if (aligned) {
                    if (aligned > UINT32_MAX)
                        aligned = UINT32_MAX;
                    result = partition_read(dev, current_lba, (uint32_t)aligned,
                                            (uint8_t *)buf + (pos - off));
                    if (result)
                        goto large_out;
                    pos += aligned * bs;
                    left -= aligned * bs;
                    continue;
                }
                if (!boundary) {
                    boundary = kmalloc((size_t)bs);
                    if (!boundary) {
                        result = OS_ERR_NO_MEMORY;
                        goto large_out;
                    }
                }
                result = partition_read(dev, current_lba, 1, boundary);
                if (result)
                    goto large_out;
                memcpy((uint8_t *)buf + (pos - off), boundary, left);
                pos += left;
                left = 0;
            }
        large_out:
            if (boundary)
                kfree(boundary);
        }
    }

    if (result < 0)
        return result;
    *ppos += (int64_t)len;
    return (ssize_t)len;
}

static ssize_t block_file_write(struct file *file, const char __user *buf, size_t len,
                                int64_t *ppos)
{
    if (!ppos || *ppos < 0 || len > UINT32_MAX || len > (uint64_t)(INT64_MAX - *ppos))
        return OS_ERR_INVALID;
    block_device_t *dev = block_file_device(file);
    if (!dev || !dev->block_size || (!buf && len))
        return OS_ERR_INVALID;
    if (!len)
        return 0;

    uint64_t off = (uint64_t)*ppos;
    uint64_t total = block_file_bytes(dev);
    if (off >= total || len > total - off)
        return OS_ERR_INVALID;
    block_device_t *disk = dev->type == BLOCK_PARTITION ? ((partition_t *)dev)->parent : dev;
    if (!disk)
        return OS_ERR_UNAVAILABLE;
    /* Mount publication takes this same gate. Keep the mounted-range check
     * and the raw write in one transaction, including aligned writes. */
    write_lock(&disk->write_gate);

    /* Raw writes overlapping a mounted filesystem would bypass ext2's
     * in-memory bitmap and inode state, even if cached sectors were retired. */
    bool mounted = false;
    if (dev->type == BLOCK_PARTITION) {
        mounted = ((partition_t *)dev)->mounted_sb != NULL;
    } else {
        real_device_t *real = (real_device_t *)dev;
        uint64_t first = off / dev->block_size;
        uint64_t last = (off + len - 1) / dev->block_size;
        list_head_t *pos;
        spin_lock(&real->children.lock);
        list_for_each(pos, &real->children.list)
        {
            partition_t *part = container_of(pos, partition_t, sibling_link);
            if (part->mounted_sb && first < part->start_lba + part->sector_count &&
                last >= part->start_lba) {
                mounted = true;
                break;
            }
        }
        spin_unlock(&real->children.lock);
    }
    if (mounted) {
        write_unlock(&disk->write_gate);
        return OS_ERR_BUSY;
    }

    uint64_t bs = dev->block_size;
    uint64_t end = off + len;
    ssize_t result = 0;

    if ((off % bs) == 0 && (len % bs) == 0) {
        uint64_t count = len / bs;
        if (count > UINT32_MAX) {
            result = OS_ERR_TOO_LARGE;
            goto raw_out;
        }
        result = partition_write_locked(dev, off / bs, (uint32_t)count, buf);
    } else {
        uint64_t start = off - (off % bs);
        uint64_t round_end = end + ((bs - (end % bs)) % bs);
        uint64_t span = round_end - start;
        if (round_end < end || span / bs > UINT32_MAX) {
            result = OS_ERR_TOO_LARGE;
            goto raw_out;
        }

        /* Both /dev/sdX and /dev/sdXN address the same physical sectors.
         * Keep every writer out between the read and the matching write. */

        if (span <= BLOCK_BOUNCE_MAX) {
            /* One bounded read-modify-write transaction. */
            uint8_t *bounce = kmalloc((size_t)span);
            if (!bounce) {
                result = OS_ERR_NO_MEMORY;
                goto raw_out;
            }
            result = partition_read(dev, start / bs, (uint32_t)(span / bs), bounce);
            if (result == 0) {
                memcpy(bounce + (off - start), buf, len);
                result = partition_write_locked(dev, start / bs, (uint32_t)(span / bs), bounce);
            }
            kfree(bounce);
        } else {
            /* Large unaligned request: boundary RMW, middle direct. */
            uint64_t pos = off;
            size_t left = len;
            size_t first = bs - (off % bs);
            if (first > left)
                first = left;
            uint8_t *boundary = NULL;
            if (first != bs) {
                boundary = kmalloc((size_t)bs);
                if (!boundary) {
                    result = OS_ERR_NO_MEMORY;
                    goto large_out;
                }
                result = partition_read(dev, pos / bs, 1, boundary);
                if (result)
                    goto large_out;
                memcpy(boundary + (pos % bs), buf, first);
                result = partition_write_locked(dev, pos / bs, 1, boundary);
                if (result)
                    goto large_out;
                pos += first;
                left -= first;
            }
            while (left) {
                uint64_t current_lba = pos / bs;
                size_t aligned = left / bs;
                if (aligned) {
                    if (aligned > UINT32_MAX)
                        aligned = UINT32_MAX;
                    result = partition_write_locked(dev, current_lba, (uint32_t)aligned,
                                                    (const uint8_t *)buf + (pos - off));
                    if (result)
                        goto large_out;
                    pos += aligned * bs;
                    left -= aligned * bs;
                    continue;
                }
                if (!boundary) {
                    boundary = kmalloc((size_t)bs);
                    if (!boundary) {
                        result = OS_ERR_NO_MEMORY;
                        goto large_out;
                    }
                }
                result = partition_read(dev, current_lba, 1, boundary);
                if (result)
                    goto large_out;
                memcpy(boundary, (const uint8_t *)buf + (pos - off), left);
                result = partition_write_locked(dev, current_lba, 1, boundary);
                if (result)
                    goto large_out;
                pos += left;
                left = 0;
            }
        large_out:
            if (boundary)
                kfree(boundary);
        }
    }

raw_out:
    write_unlock(&disk->write_gate);
    if (result < 0)
        return result;
    *ppos += (int64_t)len;
    return (ssize_t)len;
}

static int block_file_fsync(struct file *file)
{
    block_device_t *dev = block_file_device(file);
    if (!dev)
        return OS_ERR_INVALID;
    block_device_t *disk = dev->type == BLOCK_PARTITION ? ((partition_t *)dev)->parent : dev;
    if (!disk)
        return OS_ERR_UNAVAILABLE;
    return block_flush_disk(disk);
}

static int block_file_readdir(UNUSED struct file *file, UNUSED struct dirent *dirp,
                              UNUSED unsigned int count);

struct file_operations block_file_ops = {.fsync = block_file_fsync,
                                         .open = block_file_open,
                                         .read = block_file_read,
                                         .release = block_file_release,
                                         .write = block_file_write,
                                         .readdir = block_file_readdir};

static inline void disk_index_to_name(uint64_t index, char *buf);
static inline uint64_t alloc_block_id(void);
static inline uint64_t alloc_device_id(void);
static int load_primary_partition(block_device_t *disk, mbr_entry_t *ent, int index, bool locked);
static bool valid_partition_range(block_device_t *disk, uint64_t start, uint64_t count);

void init_block(void)
{
    block_mgr.block_device_id = 0;
    block_mgr.global_block_id = 0;
    spin_list_init(&block_mgr.block_list);
    spin_list_init(&block_mgr.device_list);
}

int block_register(block_device_t *dev, bool locked)
{
    dev->id = alloc_block_id();
    dev->fs_dentry = NULL;
    __atomic_store_n(&dev->state, BLOCK_ONLINE, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->in_flight_io, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->open_files, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->writes_completed, 0, __ATOMIC_SEQ_CST);
    __atomic_store_n(&dev->writes_flushed, 0, __ATOMIC_SEQ_CST);
    rwlock_init(&dev->write_gate);
    rwlock_init(&dev->cache_gate);
    mutex_init(&dev->flush_lock);
    __atomic_store_n(&dev->cache_error, 0, __ATOMIC_SEQ_CST);
    atomic_set(&dev->refcount, 1); /* registering owner */
    INIT_LIST_HEAD(&dev->global_list);
    if (dev->type == BLOCK_DISK) {
        real_device_t *real_device = (real_device_t *)dev;
        spin_list_init(&real_device->children);
        INIT_LIST_HEAD(&real_device->device_list_item);
        char buf[18];
        disk_index_to_name(alloc_device_id(), &buf[0]);
        sprintf(&dev->name[0], "sd%s", 18, &buf[0]);
    } else {
        partition_t *partition = (partition_t *)dev;
        INIT_LIST_HEAD(&partition->sibling_link);
    }

    if (!locked) {
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
    }
    int ret = devfs_block_register(dev->name, O_RDWR, &block_file_ops, dev, DENTRY_BLOCK_DEV, true);
    if (ret) {
        if (!locked) {
            write_unlock(&vfs_mgr.namespace_lock);
            write_unlock(&vfs_mgr.mount_lock);
        }
        return ret;
    }

    ret = sysfs_block_register_locked(dev);
    if (ret < 0) {
        if (__devfs_unregister_locked(dev->name) != 0)
            halt();
        if (!locked) {
            write_unlock(&vfs_mgr.namespace_lock);
            write_unlock(&vfs_mgr.mount_lock);
        }
        return ret;
    }

    /* devfs_block_register owns its inode reference; a partition also keeps
     * its parent disk alive until the partition's last reference ends. */
    if (dev->type == BLOCK_PARTITION)
        block_get(((partition_t *)dev)->parent);

    uint8_t intr = io_cli();
    spin_list_add_tail(&dev->global_list, &block_mgr.block_list);
    if (dev->type == BLOCK_DISK) {
        real_device_t *real_device = (real_device_t *)dev;
        spin_list_add_tail(&real_device->device_list_item, &block_mgr.device_list);
    } else {
        partition_t *partition = (partition_t *)dev;
        real_device_t *real_device = (real_device_t *)partition->parent;
        spin_list_add_tail(&partition->sibling_link, &real_device->children);
    }
    io_set_intr(intr);
    if (!locked) {
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);
    }
    if (dev->type == BLOCK_DISK)
        wb_printf("[ BLOCK ] block device %lu named %s registered (%lu blocks)\n", dev->id,
                  &dev->name[0], dev->total_blocks);
    return 0;
}

int block_unregister(block_device_t *dev)
{
    if (dev->type == BLOCK_DISK) {
        return -1;
    } else {
        if (sysfs_block_unregister_locked(dev) != 0)
            return -1;
        partition_t *partition = (partition_t *)dev;
        real_device_t *parent = (real_device_t *)partition->parent;
        spin_list_del_init(&dev->global_list, &block_mgr.block_list);
        spin_list_del_init(&partition->sibling_link, &parent->children);
        /* The devfs inode may still exist through a lookup, open file or
         * mount. Its final delete callback drops the other reference. */
        block_put(dev);
        return 0;
    }
}

void block_get(block_device_t *dev)
{
    atomic_inc(&dev->refcount);
}

void block_put(block_device_t *dev)
{
    if (!atomic_dec_and_test(&dev->refcount))
        return;
    if (dev->type == BLOCK_PARTITION) {
        partition_t *part = (partition_t *)dev;
        block_device_t *parent = part->parent;
        if (part->uuid)
            kfree(part->uuid);
        kfree(part);
        block_put(parent);
    } else {
        kfree(dev);
    }
}

int block_devfs_inode_delete(struct inode *inode)
{
    if (inode && inode->private_data)
        block_put(inode->private_data);
    return 0;
}

static inline uint64_t alloc_block_id(void)
{
    return __sync_fetch_and_add(&block_mgr.global_block_id, 1);
}

static inline uint64_t alloc_device_id(void)
{
    return __sync_fetch_and_add(&block_mgr.block_device_id, 1);
}

static inline void disk_index_to_name(uint64_t index, char *buf)
{
    char tmp[16];
    int i = 0;

    do {
        tmp[i++] = 'a' + (index % 26);
        index /= 26;
        if (index == 0)
            break;
        index--;
    } while (1);

    int j = 0;
    while (i--)
        buf[j++] = tmp[i];
    buf[j] = '\0';
}

static int block_disk_begin_io(block_device_t *disk)
{
    /* Use one total order for state and count: if the second state check
     * admits a callback, finish_offline must observe its count increment. */
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_ONLINE)
        return -1;
    __atomic_add_fetch(&disk->in_flight_io, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_ONLINE) {
        __atomic_sub_fetch(&disk->in_flight_io, 1, __ATOMIC_SEQ_CST);
        return -1;
    }
    return 0;
}

static void block_disk_end_io(block_device_t *disk)
{
    __atomic_sub_fetch(&disk->in_flight_io, 1, __ATOMIC_SEQ_CST);
}

int block_flush_disk(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK)
        return OS_ERR_INVALID;
    if (!disk->flush)
        return OS_ERR_UNSUPPORTED;
    if (block_disk_begin_io(disk) != 0)
        return OS_ERR_UNAVAILABLE;
    mutex_lock(&disk->flush_lock);
    int cache_ret = block_cache_submit_dirty(disk);
    write_lock(&disk->cache_gate);
    uint64_t completed = __atomic_load_n(&disk->writes_completed, __ATOMIC_SEQ_CST);
    int ret = 0;
    if (completed != __atomic_load_n(&disk->writes_flushed, __ATOMIC_SEQ_CST)) {
        ret = disk->flush(disk);
        if (ret == 0)
            __atomic_store_n(&disk->writes_flushed, completed, __ATOMIC_SEQ_CST);
        else
            wb_printf("[ BLOCK ] flush failed for %s\n", disk->name);
    }
    write_unlock(&disk->cache_gate);
    block_cache_finish_flush(disk, cache_ret == 0 && ret == 0);
    mutex_unlock(&disk->flush_lock);
    block_disk_end_io(disk);
    return cache_ret < 0 ? cache_ret : ret;
}

int block_flush_all(void)
{
    /* Device IDs increase monotonically. Take a bounded snapshot of the ID
     * space, then pin one disk at a time so flushing never holds VFS locks.
     * Removal may race us; an offline disk reports failure, and we continue. */
    uint64_t stop_id = __atomic_load_n(&block_mgr.global_block_id, __ATOMIC_ACQUIRE);
    uint64_t next_id = 0;
    int result = 0;

    while (next_id < stop_id) {
        block_device_t *disk = NULL;
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
        spin_lock(&block_mgr.device_list.lock);
        list_head_t *pos;
        list_for_each(pos, &block_mgr.device_list.list)
        {
            real_device_t *real = container_of(pos, real_device_t, device_list_item);
            block_device_t *candidate = &real->device;
            if (candidate->id >= next_id && candidate->id < stop_id &&
                (!disk || candidate->id < disk->id))
                disk = candidate;
        }
        if (disk)
            block_get(disk);
        spin_unlock(&block_mgr.device_list.lock);
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);

        if (!disk)
            break;
        next_id = disk->id + 1;
        if (block_flush_disk(disk) < 0)
            result = OS_ERR_IO;
        block_put(disk);
    }
    return result;
}

int block_disk_quiesce(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK)
        return -1;
    uint32_t online = BLOCK_ONLINE;
    __atomic_compare_exchange_n(&disk->state, &online, BLOCK_QUIESCING, false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    return 0;
}

int block_disk_prepare_unplug(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK)
        return OS_ERR_INVALID;

    real_device_t *real = (real_device_t *)disk;
    int result = OS_ERR_BUSY;
    /* sys_open, mount, and umount all hold mount_lock. Namespace changes
     * also hold namespace_lock, which protects the child partition list. */
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_ONLINE ||
        __atomic_load_n(&disk->open_files, __ATOMIC_SEQ_CST) != 0)
        goto out;
    list_head_t *pos;
    list_for_each(pos, &real->children.list)
    {
        partition_t *part = container_of(pos, partition_t, sibling_link);
        if (part->mounted_sb || __atomic_load_n(&part->device.open_files, __ATOMIC_SEQ_CST) != 0)
            goto out;
    }
    /* A successful preflight also closes the admission gate. Existing
     * callbacks are drained by the HCD before it stops and frees DMA. */
    uint32_t online = BLOCK_ONLINE;
    if (__atomic_compare_exchange_n(&disk->state, &online, BLOCK_QUIESCING, false, __ATOMIC_SEQ_CST,
                                    __ATOMIC_SEQ_CST))
        result = 0;
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return result;
}

int block_disk_cancel_unplug(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK)
        return OS_ERR_INVALID;
    uint32_t quiescing = BLOCK_QUIESCING;
    return __atomic_compare_exchange_n(&disk->state, &quiescing, BLOCK_ONLINE, false,
                                       __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
               ? 0
               : OS_ERR_UNAVAILABLE;
}

int block_disk_flush_quiesced(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK || !disk->flush ||
        __atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_QUIESCING)
        return -1;
    /* No new callbacks can enter after prepare_unplug. A concurrent sync
     * may already be using the flush callback and is counted here too. */
    while (__atomic_load_n(&disk->in_flight_io, __ATOMIC_SEQ_CST) != 0)
        sys_yield();
    mutex_lock(&disk->flush_lock);
    int cache_ret = block_cache_submit_dirty(disk);
    int ret = 0;
    if (cache_ret == 0) {
        write_lock(&disk->cache_gate);
        uint64_t completed = __atomic_load_n(&disk->writes_completed, __ATOMIC_SEQ_CST);
        if (completed != __atomic_load_n(&disk->writes_flushed, __ATOMIC_SEQ_CST)) {
            ret = disk->flush(disk);
            if (ret == 0)
                __atomic_store_n(&disk->writes_flushed, completed, __ATOMIC_SEQ_CST);
            else
                wb_printf("[ BLOCK ] flush failed for %s during unplug\n", disk->name);
        }
        write_unlock(&disk->cache_gate);
    }
    block_cache_finish_flush(disk, cache_ret == 0 && ret == 0);
    mutex_unlock(&disk->flush_lock);
    return cache_ret < 0 ? cache_ret : ret;
}

int block_disk_finish_offline(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK)
        return -1;
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) == BLOCK_OFFLINE)
        return 0;
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_QUIESCING ||
        __atomic_load_n(&disk->in_flight_io, __ATOMIC_SEQ_CST) != 0)
        return -1;
    __atomic_store_n(&disk->state, BLOCK_OFFLINE, __ATOMIC_SEQ_CST);
    return 0;
}

int block_disk_unpublish(block_device_t *disk)
{
    if (!disk || disk->type != BLOCK_DISK ||
        __atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_OFFLINE)
        return -1;
    if (block_cache_has_dirty(disk) && !disk->removable_usb)
        return OS_ERR_IO;

    real_device_t *real = (real_device_t *)disk;
    uint64_t lost_files = file_cache_discard_offline_disk(disk);
    if (lost_files)
        wb_printf("[ BLOCK ] %s removed with %lu dirty file pages lost\n", disk->name, lost_files);
    uint64_t lost = block_cache_forget_disk(disk);
    if (lost)
        wb_printf("[ BLOCK ] %s removed with %lu dirty cache blocks lost\n", disk->name, lost);
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    list_head_t *pos, *next;
    list_for_each_safe(pos, next, &real->children.list)
    {
        partition_t *part = container_of(pos, partition_t, sibling_link);
        if (__devfs_unregister_locked(part->device.name) != 0 ||
            block_unregister(&part->device) != 0)
            goto fail;
    }
    if (__devfs_unregister_locked(disk->name) != 0)
        goto fail;
    if (sysfs_block_unregister_locked(disk) != 0)
        goto fail;

    spin_list_del_init(&disk->global_list, &block_mgr.block_list);
    spin_list_del_init(&real->device_list_item, &block_mgr.device_list);
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    block_put(disk); /* registering owner; inode/children may still hold it */
    return 0;

fail:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return -1;
}

int partition_read(block_device_t *dev, uint64_t lba, uint32_t cnt, void *buf)
{
    if (!dev)
        return OS_ERR_INVALID;
    if (lba > dev->total_blocks || cnt > dev->total_blocks - lba)
        return OS_ERR_INVALID;
    block_device_t *disk = dev;
    uint64_t disk_lba = lba;
    if (dev->type == BLOCK_PARTITION) {
        partition_t *part = (partition_t *)dev;
        if (!part->parent)
            return OS_ERR_UNAVAILABLE;
        if (part->start_lba > part->parent->total_blocks ||
            part->sector_count > part->parent->total_blocks - part->start_lba)
            return OS_ERR_BAD_FORMAT;
        disk = part->parent;
        disk_lba += part->start_lba;
    }
    if (!disk->read)
        return OS_ERR_UNSUPPORTED;
    if (block_disk_begin_io(disk) != 0)
        return OS_ERR_UNAVAILABLE;
    int ret = block_cache_eligible(disk) ? block_cache_read(disk, disk_lba, cnt, buf)
                                         : disk->read(disk, disk_lba, cnt, buf);
    block_disk_end_io(disk);
    return ret;
}

static int partition_write_locked(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf)
{
    if (!dev)
        return OS_ERR_INVALID;
    if (lba > dev->total_blocks || cnt > dev->total_blocks - lba)
        return OS_ERR_INVALID;
    block_device_t *disk = dev;
    uint64_t disk_lba = lba;
    if (dev->type == BLOCK_PARTITION) {
        partition_t *part = (partition_t *)dev;
        if (!part->parent)
            return OS_ERR_UNAVAILABLE;
        if (part->start_lba > part->parent->total_blocks ||
            part->sector_count > part->parent->total_blocks - part->start_lba)
            return OS_ERR_BAD_FORMAT;
        disk = part->parent;
        disk_lba += part->start_lba;
    }
    if (!disk->write)
        return OS_ERR_UNSUPPORTED;
    if (block_cache_eligible(disk) && block_cache_range_dirty(disk, disk_lba, cnt)) {
        int flush_ret = block_flush_disk(disk);
        if (flush_ret < 0)
            return flush_ret;
    }
    if (block_disk_begin_io(disk) != 0)
        return OS_ERR_UNAVAILABLE;
    read_lock(&disk->cache_gate);
    int ret = disk->write(disk, disk_lba, cnt, buf);
    if (cnt)
        __atomic_add_fetch(&disk->writes_completed, 1, __ATOMIC_SEQ_CST);
    read_unlock(&disk->cache_gate);
    block_disk_end_io(disk);
    if (block_cache_eligible(disk))
        block_cache_invalidate(disk, disk_lba, cnt);
    return ret;
}

int partition_write(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf)
{
    if (!dev)
        return OS_ERR_INVALID;
    block_device_t *disk = dev->type == BLOCK_PARTITION ? ((partition_t *)dev)->parent : dev;
    if (!disk)
        return OS_ERR_UNAVAILABLE;
    write_lock(&disk->write_gate);
    int ret = partition_write_locked(dev, lba, cnt, buf);
    write_unlock(&disk->write_gate);
    return ret;
}

int partition_write_fs(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf)
{
    if (!dev || lba > dev->total_blocks || cnt > dev->total_blocks - lba)
        return OS_ERR_INVALID;
    block_device_t *disk = dev;
    uint64_t disk_lba = lba;
    if (dev->type == BLOCK_PARTITION) {
        partition_t *part = (partition_t *)dev;
        disk = part->parent;
        if (!disk || part->start_lba > disk->total_blocks ||
            part->sector_count > disk->total_blocks - part->start_lba)
            return OS_ERR_UNAVAILABLE;
        disk_lba += part->start_lba;
    }
    if (!disk->write)
        return OS_ERR_UNSUPPORTED;
    read_lock(&disk->write_gate);
    int ret;
    if (block_cache_eligible(disk) && block_cache_get_mode() == BLOCK_CACHE_WRITEBACK &&
        disk->flush) {
        if (block_disk_begin_io(disk) != 0) {
            read_unlock(&disk->write_gate);
            return OS_ERR_UNAVAILABLE;
        }
        ret = block_cache_write(disk, disk_lba, cnt, buf);
        block_disk_end_io(disk);
    } else {
        ret = partition_write_locked(dev, lba, cnt, buf);
    }
    read_unlock(&disk->write_gate);
    return ret;
}

static int block_file_open(struct inode *inode, UNUSED struct file *file)
{
    if (!inode || !inode->private_data)
        return OS_ERR_UNAVAILABLE;
    block_device_t *dev = inode->private_data;
    block_device_t *disk = dev->type == BLOCK_PARTITION ? ((partition_t *)dev)->parent : dev;
    if (!disk || disk->type != BLOCK_DISK ||
        __atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_ONLINE)
        return OS_ERR_UNAVAILABLE;
    __atomic_add_fetch(&dev->open_files, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&disk->state, __ATOMIC_SEQ_CST) != BLOCK_ONLINE) {
        __atomic_sub_fetch(&dev->open_files, 1, __ATOMIC_SEQ_CST);
        return OS_ERR_UNAVAILABLE;
    }
    return 0;
}

static int block_file_release(struct inode *inode, UNUSED struct file *file)
{
    if (!inode || !inode->private_data)
        return -1;
    block_device_t *dev = inode->private_data;
    __atomic_sub_fetch(&dev->open_files, 1, __ATOMIC_SEQ_CST);
    return 0;
}

static int block_file_readdir(UNUSED struct file *file, UNUSED struct dirent *dirp,
                              UNUSED unsigned int count)
{
    return OS_ERR_NOT_DIR;
}

int block_refresh_uuid(partition_t *part)
{
    switch (part->part_type) {
        case PARTITION_LINUX:
            return ext2_read_uuid(part);
        default:
            return OS_ERR_UNSUPPORTED;
    }
}

int write_uuid(partition_t *part, char uuid[37])
{
    char *new_uuid = kmalloc(37);
    if (!new_uuid) {
        return OS_ERR_NO_MEMORY;
    }
    memcpy(new_uuid, uuid, 37);
    switch (part->part_type) {
        case PARTITION_LINUX:
            int ret = ext2_write_uuid(part, new_uuid);
            if (!ret) {
                if (part->uuid)
                    kfree(part->uuid);
                part->uuid = new_uuid;
                return 0;
            } else {
                kfree(new_uuid);
                return ret;
            }
        default:
            kfree(new_uuid);
            return OS_ERR_UNSUPPORTED;
    }
}

static int load_primary_partition(block_device_t *disk, mbr_entry_t *ent, int index, bool locked)
{
    if (ent->sector_count == 0)
        return 0;
    if (!valid_partition_range(disk, ent->start_lba, ent->sector_count)) {
        wb_printf("[  MBR  ] ignoring invalid primary partition %d\n", index + 1);
        return 0;
    }

    partition_t *part = kmalloc(sizeof(partition_t));
    if (!part)
        return OS_ERR_NO_MEMORY;
    memset(part, 0, sizeof(partition_t));

    part->parent = disk;
    part->start_lba = ent->start_lba;
    part->sector_count = ent->sector_count;
    part->part_type = ent->type;
    part->bootable = ent->bootable;
    part->mounted_sb = NULL;
    part->uuid = NULL;

    part->device.type = BLOCK_PARTITION;
    part->device.block_size = disk->block_size;
    part->device.total_blocks = (uint64_t)ent->sector_count;
    part->device.read = partition_read;
    part->device.write = partition_write;
    part->device.private_data = part;

    sprintf(&part->device.name[0], "%s%d", 18, &part->parent->name[0], index + 1);

    int registered = block_register(&part->device, locked);
    if (registered < 0) {
        wb_printf("[  MBR  ] failed to register primary partition %d\n", index + 1);
        kfree(part);
        return registered;
    }

    (void)block_refresh_uuid(part);

    wb_printf("[  MBR  ] loaded primary partition %s start=%u sectors=%u type=0x%x uuid=%s \n",
              part->device.name, ent->start_lba, ent->sector_count, ent->type,
              part->uuid ? part->uuid : "unknown");
    return 0;
}

static int is_extended_type(uint8_t type)
{
    return (type == 0x05 || type == 0x0F || type == 0x85);
}

static bool valid_partition_range(block_device_t *disk, uint64_t start, uint64_t count)
{
    /* Subtract after checking start so start + count cannot wrap around. */
    return start != 0 && count != 0 && start < disk->total_blocks &&
           count <= disk->total_blocks - start;
}

static int scan_extended(block_device_t *disk, uint32_t ext_base_lba, uint32_t ext_sectors,
                         bool locked, uint8_t *buffer)
{
    uint64_t current_ebr = ext_base_lba;
    uint64_t ext_end = (uint64_t)ext_base_lba + ext_sectors;
    int logical_index = 5; // 逻辑分区从5开始
    int safety = 0;
    while (1) {
        if (safety++ > 32) {
            wb_printf("[  MBR  ] extended chain too long, abort\n");
            return OS_ERR_BAD_FORMAT;
        }
        if (current_ebr >= ext_end) {
            wb_printf("[  MBR  ] EBR outside extended partition\n");
            return OS_ERR_BAD_FORMAT;
        }
        if (partition_read(disk, current_ebr, 1, buffer) != 0) {
            wb_printf("[  MBR  ] failed reading EBR\n");
            return OS_ERR_IO;
        }
        mbr_t *ebr = (mbr_t *)buffer;
        if (ebr->signature != MBR_SIGNATURE) {
            wb_printf("[  MBR  ] invalid EBR signature\n");
            return OS_ERR_BAD_FORMAT;
        }
        mbr_entry_t *part_entry = &ebr->entry[0];
        mbr_entry_t *next_entry = &ebr->entry[1];
        /* Logical partition numbers follow EBR positions, even if an entry is invalid. */
        int partition_number = logical_index++;
        if (part_entry->type != 0 && part_entry->sector_count != 0) {
            uint64_t abs_start = current_ebr + (uint64_t)part_entry->start_lba;
            if (!valid_partition_range(disk, abs_start, part_entry->sector_count) ||
                abs_start >= ext_end || part_entry->sector_count > ext_end - abs_start) {
                wb_printf("[  MBR  ] ignoring invalid logical partition %d\n", partition_number);
                goto next_ebr;
            }

            partition_t *part = kmalloc(sizeof(partition_t));
            if (!part)
                return OS_ERR_NO_MEMORY;
            memset(part, 0, sizeof(partition_t));

            part->parent = disk;
            part->start_lba = abs_start;
            part->sector_count = part_entry->sector_count;
            part->part_type = part_entry->type;
            part->bootable = part_entry->bootable;
            part->mounted_sb = NULL;
            part->uuid = NULL;

            part->device.type = BLOCK_PARTITION;
            part->device.block_size = disk->block_size;
            part->device.total_blocks = (uint64_t)part_entry->sector_count;
            part->device.read = partition_read;
            part->device.write = partition_write;
            part->device.private_data = part;
            sprintf(part->device.name, "%s%d", (uint32_t)sizeof(part->device.name), disk->name,
                    partition_number);
            int registered = block_register(&part->device, locked);
            if (registered < 0) {
                wb_printf("[  MBR  ] failed to register logical partition %d\n", partition_number);
                kfree(part);
                return registered;
            }

            (void)block_refresh_uuid(part);

            wb_printf("[  MBR  ] loaded logical partition %s start=%lu size=%u type=0x%x uuid=%s\n",
                      part->device.name, abs_start, part_entry->sector_count, part_entry->type,
                      part->uuid ? part->uuid : "unknown");
        }
    next_ebr:
        if (next_entry->type == 0 || next_entry->sector_count == 0) {
            break;
        }

        if (!is_extended_type(next_entry->type) || !next_entry->start_lba ||
            next_entry->start_lba >= ext_sectors ||
            next_entry->sector_count > ext_sectors - next_entry->start_lba) {
            wb_printf("[  MBR  ] invalid next EBR link\n");
            return OS_ERR_BAD_FORMAT;
        }
        current_ebr = (uint64_t)ext_base_lba + next_entry->start_lba;
    }
    return 0;
}

void read_partitions(void)
{
    list_head_t *pos;
    list_for_each(pos, &block_mgr.device_list.list)
    {
        real_device_t *device = container_of(pos, real_device_t, device_list_item);
        mbr_scan(&device->device, false);
    }
}

int mbr_scan(block_device_t *disk, bool locked)
{
    if (!disk)
        return OS_ERR_INVALID;
    if (disk->block_size != 512 && disk->block_size != 4096) {
        wb_printf("[  MBR  ] unsupported sector size\n");
        return OS_ERR_UNSUPPORTED;
    }
    uint8_t *buffer = kmalloc(disk->block_size);
    if (!buffer)
        return OS_ERR_NO_MEMORY;
    int failure = OS_ERR_BAD_FORMAT;
    if (partition_read(disk, 0, 1, buffer) != 0) {
        wb_printf("[  MBR  ] failed to read LBA0\n");
        failure = OS_ERR_IO;
        goto invalid;
    }
    mbr_t *mbr = (mbr_t *)buffer;
    if (mbr->signature != MBR_SIGNATURE) {
        wb_printf("[  MBR  ] invalid signature\n");
        goto invalid;
    }
    /* An extended scan reuses buffer; retain the primary entries first. */
    mbr_entry_t entries[MBR_PART_COUNT];
    memcpy(entries, mbr->entry, sizeof(entries));
    for (int i = 0; i < MBR_PART_COUNT; i++) {
        if (entries[i].type == GPT_PROTECTIVE_TYPE) {
            kfree(buffer);
            return gpt_scan(disk, locked);
        }
    }
    /* Partition registration publishes devfs nodes as it scans. Keep VFS
     * readers out until the scan either succeeds or removes its new nodes. */
    if (!locked) {
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
    }
    real_device_t *real = (real_device_t *)disk;
    list_head_t *old_tail = real->children.list.prev;
    int ret = 0;
    for (int i = 0; i < MBR_PART_COUNT; i++) {
        mbr_entry_t *ent = &entries[i];
        if (ent->type == 0)
            continue;
        if (is_extended_type(ent->type)) {
            if (!valid_partition_range(disk, ent->start_lba, ent->sector_count)) {
                wb_printf("[  MBR  ] ignoring invalid extended partition %d\n", i + 1);
                continue;
            }
            wb_printf("[  MBR  ] extended found at %u\n", ent->start_lba);
            int scanned = scan_extended(disk, ent->start_lba, ent->sector_count, true, buffer);
            if (scanned < 0) {
                ret = scanned;
                break;
            }
        } else {
            int loaded = load_primary_partition(disk, ent, i, true);
            if (loaded < 0) {
                ret = loaded;
                break;
            }
        }
    }
    if (ret) {
        /* Existing children precede old_tail; only this scan's additions
         * belong to the rollback. block_unregister also releases the UUID. */
        list_head_t *pos = old_tail->next;
        while (pos != &real->children.list) {
            list_head_t *next = pos->next;
            partition_t *part = container_of(pos, partition_t, sibling_link);
            if (__devfs_unregister_locked(part->device.name) != 0 ||
                block_unregister(&part->device) != 0)
                wb_printf("[  MBR  ] failed to roll back partition %s\n", part->device.name);
            pos = next;
        }
    }
    if (!locked) {
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);
    }
    kfree(buffer);
    return ret;

invalid:
    kfree(buffer);
    return failure;
}

extern char rootuuid[37];

static int ensure_system_directory(const char *path, int mode)
{
    int fd = sys_open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd >= 0) {
        sys_close(fd);
        return 0;
    }
    return sys_mkdir(path, mode);
}

void mount_root(void)
{
    block_device_t *dev;
    partition_t *target = NULL;
    list_for_each_entry(dev, &block_mgr.block_list.list, global_list)
    {
        if (dev->type == BLOCK_PARTITION) {
            partition_t *part = (void *)dev;
            if (part->uuid && !strncmp((const char *)part->uuid, (const char *)rootuuid, 37)) {
                target = part;
                break;
            }
        }
    }
    if (!target) {
        color_printf("[ PANIC ] root uuid(%s) not found!!!\n", VIEW_COLOR_RED, VIEW_COLOR_WHITE,
                     rootuuid);
        halt();
    } else {
        if (vfs_mount(target, "/persist", 0)) {
            color_printf("[ PANIC ] mount root uuid(%s) failed!!!\n", VIEW_COLOR_RED,
                         VIEW_COLOR_WHITE, rootuuid);
            halt();
        } else {
            const char *system_dirs[] = {"/persist/dev", "/persist/sys",    "/persist/run",
                                         "/persist/tmp", "/persist/boot",   "/persist/mnt",
                                         "/persist/usr", "/persist/usr/lib"};
            for (unsigned i = 0; i < sizeof(system_dirs) / sizeof(system_dirs[0]); i++) {
                if (ensure_system_directory(system_dirs[i], 0755) != 0) {
                    wb_printf("[ PANIC ] cannot prepare SYSTEM directory %s\n", system_dirs[i]);
                    halt();
                }
            }
            if (vfs_promote_system_root() != 0 || vfs_mount(NULL, "/run", FS_TYPE_RAMFS) != 0 ||
                sys_mkdir("/run/os", 0755) != 0 || vfs_mount(NULL, "/tmp", FS_TYPE_RAMFS) != 0) {
                wb_printf("[ PANIC ] cannot make SYSTEM the root filesystem\n");
                halt();
            }
            wb_printf("[  VFS  ] SYSTEM mounted as / (uuid %s)\n", rootuuid);
            /* The bootable partition on the root disk is our BOOT volume.
             * A second bootable candidate is ambiguous, so leave it alone. */
            partition_t *boot = NULL;
            bool ambiguous = false;
            list_for_each_entry(dev, &block_mgr.block_list.list, global_list)
            {
                if (dev->type != BLOCK_PARTITION)
                    continue;
                partition_t *part = (partition_t *)dev;
                if (part == target || part->parent != target->parent || !part->bootable)
                    continue;
                if (boot)
                    ambiguous = true;
                boot = part;
            }
            if (boot && !ambiguous && vfs_mount(boot, "/boot", 0) == 0) {
                int marker = sys_open("/boot/osx64-boot.marker", O_RDONLY, 0);
                if (marker >= 0) {
                    char text[sizeof("osx64 boot partition\n") - 1];
                    ssize_t n = kernel_read(marker, text, sizeof(text));
                    sys_close(marker);
                    if (n == sizeof(text) &&
                        memcmp(text, "osx64 boot partition\n", sizeof(text)) == 0) {
                        wb_printf("[  VFS  ] BOOT mounted at /boot\n");
                        return;
                    }
                }
                (void)sys_umount("/boot");
            }
            wb_printf("[  VFS  ] BOOT partition unavailable or ambiguous\n");
        }
    }
}
