#include "fs/file_cache.h"
#include "fs/block.h"
#include "fs/block_cache.h"
#include "task.h"
#include "mm/mm.h"
#include "lib/string.h"

int sys_sleep_ms(uint32_t milliseconds);

#define FILE_CACHE_DEFAULT_LIMIT (64ULL * 1024 * 1024)
#define FILE_CACHE_DEFAULT_SINGLE (16ULL * 1024 * 1024)
#define FILE_CACHE_MIN_LIMIT (64ULL * 1024)
#define FILE_CACHE_MIN_SINGLE (16ULL * 1024)

typedef struct file_cache {
    uint8_t *data;
    uint64_t length;
    uint64_t capacity;
    bool valid;
    bool loading;
    inode_t *inode;
    list_head_t list;
} file_cache_t;

static spinlock_t cache_lock;
static uint64_t cache_limit = FILE_CACHE_DEFAULT_LIMIT;
static uint64_t cache_single = FILE_CACHE_DEFAULT_SINGLE;
static uint64_t cache_bytes;
static uint64_t cache_files;
static uint64_t cache_hits;
static uint64_t cache_misses;
static uint64_t cache_bypass_budget;
static uint64_t cache_bypass_large;
static uint64_t cache_load_failures;
static uint64_t cache_invalidations;
static list_head_t cache_list;

int file_cache_init(void)
{
    spin_lock_init(&cache_lock);
    INIT_LIST_HEAD(&cache_list);
    return 0;
}

void file_cache_get_limits(uint64_t *limit, uint64_t *single_file)
{
    spin_lock(&cache_lock);
    if (limit) *limit = cache_limit;
    if (single_file) *single_file = cache_single;
    spin_unlock(&cache_lock);
}

int file_cache_set_limits(uint64_t limit, uint64_t single_file)
{
    if (limit < FILE_CACHE_MIN_LIMIT || single_file < FILE_CACHE_MIN_SINGLE)
        return OS_ERR_INVALID;
    /* A per-file limit above the total budget is harmless: the total still
     * caps admission, and allowing it makes sysfs updates order-independent. */
    spin_lock(&cache_lock);
    cache_limit = limit;
    cache_single = single_file;
    spin_unlock(&cache_lock);
    return 0;
}

void file_cache_get_stats(uint64_t *bytes, uint64_t *files,
                          uint64_t *hits, uint64_t *misses,
                          uint64_t *bypass_budget, uint64_t *bypass_large,
                          uint64_t *load_failures, uint64_t *invalidations)
{
    spin_lock(&cache_lock);
    if (bytes) *bytes = cache_bytes;
    if (files) *files = cache_files;
    if (hits) *hits = cache_hits;
    if (misses) *misses = cache_misses;
    if (bypass_budget) *bypass_budget = cache_bypass_budget;
    if (bypass_large) *bypass_large = cache_bypass_large;
    if (load_failures) *load_failures = cache_load_failures;
    if (invalidations) *invalidations = cache_invalidations;
    spin_unlock(&cache_lock);
}

static bool cache_eligible(const inode_t *inode)
{
    return inode && inode->sb && inode->sb->fs_type == PARTITION_LINUX &&
           S_ISREG(inode->mode);
}

static bool block_cache_covers(const struct file *file)
{
    return file && file->inode && file->inode->sb &&
           file->inode->sb->part &&
           block_cache_eligible(file->inode->sb->part->parent);
}

void file_cache_invalidate(inode_t *inode)
{
    if (!inode)
        return;
    file_cache_t *cache = NULL;
    spin_lock(&cache_lock);
    cache = inode->data_cache;
    if (cache) {
        inode->data_cache = NULL;
        list_del_init(&cache->list);
        if (cache->valid || cache->loading) {
            if (cache_bytes >= cache->length)
                cache_bytes -= cache->length;
            else
                cache_bytes = 0;
            if (cache_files)
                cache_files--;
        }
        cache_invalidations++;
    }
    spin_unlock(&cache_lock);
    if (cache) {
        if (cache->data) kfree(cache->data);
        kfree(cache);
    }
}

void file_cache_inode_release(inode_t *inode)
{
    file_cache_invalidate(inode);
}

/* Fill an entry from the filesystem while the caller holds i_meta_lock for
 * reading.  The entry is not visible as valid until the copy completes. */
static ssize_t cache_fill(struct file *file, file_cache_t *cache, uint64_t size)
{
    int64_t offset = 0;
    uint64_t got = 0;
    while (got < size) {
        ssize_t n = file->file_ops->read(file, (char *)cache->data + got,
                                         (size_t)(size - got), &offset);
        if (n <= 0)
            break;
        got += (uint64_t)n;
    }
    if (!got)
        return OS_ERR_IO;
    cache->length = got;
    return (ssize_t)got;
}

ssize_t file_cache_read(struct file *file, char *buf, size_t count,
                        bool *handled)
{
    if (handled) *handled = false;
    /* Do not keep a second, whole-file copy when the block cache is active. */
    if (block_cache_covers(file))
        return -1;
    if (!file || !file->file_ops || !file->file_ops->read || !count ||
        !cache_eligible(file->inode))
        return -1;

    inode_t *inode = file->inode;
    uint64_t offset = file->pos;
    uint64_t size = inode->size;
    if (!size) {
        if (handled) *handled = true;
        return 0;
    }

    file_cache_t *cache = NULL;
    spin_lock(&cache_lock);
    cache = inode->data_cache;
    if (cache && cache->valid) {
        if (offset < cache->length) {
            uint64_t available = cache->length - offset;
            uint64_t take = count < available ? count : available;
            cache_hits++;
            memcpy(buf, cache->data + offset, (size_t)take);
            spin_unlock(&cache_lock);
            file->pos += take;
            if (handled) *handled = true;
            return (ssize_t)take;
        }
        if (offset >= cache->length && inode->size == cache->length) {
            cache_hits++;
            spin_unlock(&cache_lock);
            if (handled) *handled = true;
            return 0;
        }
        /* The cache is shorter than the file; drop it and bypass. */
        spin_unlock(&cache_lock);
        file_cache_invalidate(inode);
        return -1;
    }
    if (cache) {
        /* Another reader is filling it; use direct I/O rather than wait. */
        spin_unlock(&cache_lock);
        return -1;
    }
    if (size > cache_single) {
        cache_bypass_large++;
        spin_unlock(&cache_lock);
        return -1;
    }
    if (size > UINT32_MAX || cache_bytes + size > cache_limit ||
        cache_bytes + size < cache_bytes) {
        cache_bypass_budget++;
        spin_unlock(&cache_lock);
        return -1;
    }
    spin_unlock(&cache_lock);

    file_cache_t *fresh = kmalloc(sizeof(*fresh));
    uint8_t *data = kmalloc((uint32_t)size);
    if (!fresh || !data) {
        if (fresh) kfree(fresh);
        if (data) kfree(data);
        spin_lock(&cache_lock);
        cache_load_failures++;
        spin_unlock(&cache_lock);
        return -1;
    }
    memset(fresh, 0, sizeof(*fresh));
    fresh->data = data;
    fresh->capacity = size;
    fresh->length = size;
    fresh->loading = true;
    fresh->inode = inode;

    spin_lock(&cache_lock);
    if (inode->data_cache || cache_bytes + size > cache_limit) {
        cache_bypass_budget++;
        spin_unlock(&cache_lock);
        kfree(data);
        kfree(fresh);
        return -1;
    }
    inode->data_cache = fresh;
    list_add_tail(&fresh->list, &cache_list);
    cache_bytes += size;
    cache_files++;
    cache_misses++;
    spin_unlock(&cache_lock);

    ssize_t loaded = cache_fill(file, fresh, size);
    if (loaded <= 0) {
        spin_lock(&cache_lock);
        if (inode->data_cache == fresh) {
            inode->data_cache = NULL;
            list_del_init(&fresh->list);
            if (cache_bytes >= size) cache_bytes -= size;
            else cache_bytes = 0;
            if (cache_files) cache_files--;
        }
        cache_load_failures++;
        spin_unlock(&cache_lock);
        kfree(data);
        kfree(fresh);
        return -1;
    }

    spin_lock(&cache_lock);
    fresh->loading = false;
    fresh->valid = true;
    if (fresh->length < size) {
        if (cache_bytes >= size - fresh->length)
            cache_bytes -= size - fresh->length;
        else
            cache_bytes = 0;
    }
    uint64_t available = fresh->length > offset ? fresh->length - offset : 0;
    uint64_t take = count < available ? count : available;
    if (take)
        memcpy(buf, fresh->data + offset, (size_t)take);
    spin_unlock(&cache_lock);
    file->pos += take;
    if (handled) *handled = true;
    return (ssize_t)take;
}

void file_cache_invalidate_all(void)
{
    for (;;) {
        file_cache_t *cache = NULL;
        spin_lock(&cache_lock);
        if (list_empty(&cache_list)) {
            spin_unlock(&cache_lock);
            return;
        }
        cache = list_first_entry(&cache_list, file_cache_t, list);
        if (cache->loading) {
            spin_unlock(&cache_lock);
            /* The loader owns the entry; let it finish, then retry. */
            (void)sys_sleep_ms(1);
            continue;
        }
        list_del_init(&cache->list);
        if (cache->inode && cache->inode->data_cache == cache)
            cache->inode->data_cache = NULL;
        if (cache_bytes >= cache->length)
            cache_bytes -= cache->length;
        else
            cache_bytes = 0;
        if (cache_files)
            cache_files--;
        cache_invalidations++;
        spin_unlock(&cache_lock);
        if (cache->data) kfree(cache->data);
        kfree(cache);
    }
}

void file_cache_write(struct file *file, uint64_t offset,
                      const char *buf, size_t count)
{
    if (block_cache_covers(file))
        return;
    if (!file || !file->inode || !count || !cache_eligible(file->inode))
        return;
    inode_t *inode = file->inode;
    spin_lock(&cache_lock);
    file_cache_t *cache = inode->data_cache;
    if (!cache || !cache->valid || cache->loading ||
        offset > cache->length || count > cache->length - offset) {
        spin_unlock(&cache_lock);
        /* Extending writes invalidate rather than grow the whole-file cache. */
        if (cache)
            file_cache_invalidate(inode);
        return;
    }
    memcpy(cache->data + offset, buf, count);
    spin_unlock(&cache_lock);
}
