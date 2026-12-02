#include "fs/block_cache.h"
#include "fs/file_cache.h"
#include "fs/block.h"
#include "lib/safelist.h"
#include "lib/timer.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "task.h"
#include "const.h"

#define CACHE_BLOCK_BYTES 4096U
#define CACHE_HASH_BUCKETS 4096U
#define CACHE_FLUSH_BATCH 128U
/* Common 32 KiB I/O batch; both AHCI and USB drivers can split it further. */
#define CACHE_IO_MAX_BLOCKS 8U

typedef struct cache_entry {
    block_device_t *disk;
    uint64_t offset;
    uint64_t first_gen;
    uint64_t last_gen;
    uint64_t sent_gen;
    uint64_t first_dirty_ns;
    uint64_t last_dirty_ns;
    uint64_t visit_epoch;
    uint32_t refs;
    bool valid;
    bool dirty;
    bool pending;
    bool stale;
    mutex_t io_lock;
    uint8_t *data;
    list_head_t hash_link;
    list_head_t age_link;
} cache_entry_t;

static struct {
    spinlock_t lock;
    list_head_t hash[CACHE_HASH_BUCKETS];
    list_head_t clean;
    list_head_t dirty;
    uint64_t bytes;
    uint64_t dirty_bytes;
    uint64_t generation;
    uint64_t flush_epoch;
    uint64_t hits;
    uint64_t misses;
    uint64_t read_fill_blocks;
    uint64_t read_fill_commands;
    uint64_t writeback_blocks;
    uint64_t writeback_commands;
    uint64_t writeback_errors;
} cache;

static enum block_cache_mode mode = BLOCK_CACHE_DEFAULT;

void block_cache_set_mode(enum block_cache_mode selected)
{
    mode = selected;
}

enum block_cache_mode block_cache_get_mode(void)
{
    return mode;
}

void block_cache_get_stats(block_cache_stats_t *out)
{
    if (!out) return;
    spin_lock(&cache.lock);
    out->bytes = cache.bytes;
    out->dirty_bytes = cache.dirty_bytes;
    out->hits = cache.hits;
    out->misses = cache.misses;
    out->read_fill_blocks = cache.read_fill_blocks;
    out->read_fill_commands = cache.read_fill_commands;
    out->writeback_blocks = cache.writeback_blocks;
    out->writeback_commands = cache.writeback_commands;
    out->writeback_errors = cache.writeback_errors;
    spin_unlock(&cache.lock);
}

void block_cache_init(void)
{
    spin_lock_init(&cache.lock);
    for (uint32_t i = 0; i < CACHE_HASH_BUCKETS; i++)
        INIT_LIST_HEAD(&cache.hash[i]);
    INIT_LIST_HEAD(&cache.clean);
    INIT_LIST_HEAD(&cache.dirty);
}

bool block_cache_eligible(block_device_t *disk)
{
    return mode != BLOCK_CACHE_OFF && disk && disk->read &&
           (disk->bus == BLOCK_BUS_AHCI || disk->bus == BLOCK_BUS_USB) &&
           disk->block_size && disk->block_size <= CACHE_BLOCK_BYTES &&
           CACHE_BLOCK_BYTES % disk->block_size == 0;
}

static uint32_t cache_hash(block_device_t *disk, uint64_t offset)
{
    uint64_t key = (offset >> 12) ^ ((uintptr_t)disk >> 4);
    key ^= key >> 23;
    return (uint32_t)key & (CACHE_HASH_BUCKETS - 1);
}

/* cache.lock protects the hash, age lists, counters and refs. */
static cache_entry_t *find_locked(block_device_t *disk, uint64_t offset)
{
    list_head_t *head = &cache.hash[cache_hash(disk, offset)];
    list_head_t *pos;
    list_for_each(pos, head) {
        cache_entry_t *entry = container_of(pos, cache_entry_t, hash_link);
        if (entry->disk == disk && entry->offset == offset)
            return entry;
    }
    return NULL;
}

static void free_entry(cache_entry_t *entry)
{
    block_put(entry->disk);
    kfree(entry->data);
    kfree(entry);
}

/* Return an entry with io_lock held. A newly inserted entry is held locked
 * before publication, so concurrent readers cannot see an incomplete fill. */
static cache_entry_t *get_entry(block_device_t *disk, uint64_t offset)
{
    cache_entry_t *candidate = NULL;
    for (;;) {
        cache_entry_t *victim = NULL;
        spin_lock(&cache.lock);
        cache_entry_t *entry = find_locked(disk, offset);
        if (entry) {
            cache.hits++;
            entry->refs++;
            if (!entry->dirty)
                list_move_tail(&entry->age_link, &cache.clean);
            spin_unlock(&cache.lock);
            if (candidate) {
                mutex_unlock(&candidate->io_lock);
                kfree(candidate->data);
                kfree(candidate);
            }
            mutex_lock(&entry->io_lock);
            spin_lock(&cache.lock);
            bool stale = entry->stale;
            spin_unlock(&cache.lock);
            if (stale) {
                mutex_unlock(&entry->io_lock);
                spin_lock(&cache.lock);
                if (--entry->refs == 0) {
                    spin_unlock(&cache.lock);
                    free_entry(entry);
                } else {
                    spin_unlock(&cache.lock);
                }
                candidate = NULL;
                continue;
            }
            return entry;
        }
        if (!candidate) cache.misses++;
        if (candidate && cache.bytes < BLOCK_CACHE_DATA_LIMIT_BYTES) {
            block_get(disk);
            candidate->disk = disk;
            candidate->offset = offset;
            candidate->refs = 1;
            list_add_tail(&candidate->hash_link,
                          &cache.hash[cache_hash(disk, offset)]);
            list_add_tail(&candidate->age_link, &cache.clean);
            cache.bytes += CACHE_BLOCK_BYTES;
            spin_unlock(&cache.lock);
            return candidate;
        }
        if (cache.bytes >= BLOCK_CACHE_DATA_LIMIT_BYTES) {
            list_head_t *pos;
            list_for_each(pos, &cache.clean) {
                entry = container_of(pos, cache_entry_t, age_link);
                if (entry->refs == 0) {
                    victim = entry;
                    list_del_init(&entry->hash_link);
                    list_del_init(&entry->age_link);
                    cache.bytes -= CACHE_BLOCK_BYTES;
                    break;
                }
            }
        }
        spin_unlock(&cache.lock);
        if (victim) {
            free_entry(victim);
            continue;
        }
        if (candidate) {
            mutex_unlock(&candidate->io_lock);
            kfree(candidate->data);
            kfree(candidate);
            return NULL;
        }
        candidate = kmalloc(sizeof(*candidate));
        if (!candidate) return NULL;
        memset(candidate, 0, sizeof(*candidate));
        candidate->data = kmalloc(CACHE_BLOCK_BYTES);
        if (!candidate->data) {
            kfree(candidate);
            return NULL;
        }
        mutex_init(&candidate->io_lock);
        mutex_lock(&candidate->io_lock);
        INIT_LIST_HEAD(&candidate->hash_link);
        INIT_LIST_HEAD(&candidate->age_link);
    }
}

static void unpin_entry(cache_entry_t *entry)
{
    spin_lock(&cache.lock);
    bool free_now = --entry->refs == 0 && entry->stale;
    spin_unlock(&cache.lock);
    if (free_now) free_entry(entry);
}

static void put_entry(cache_entry_t *entry)
{
    mutex_unlock(&entry->io_lock);
    unpin_entry(entry);
}

static void discard_entry(cache_entry_t *entry)
{
    spin_lock(&cache.lock);
    if (!entry->stale) {
        list_del_init(&entry->hash_link);
        list_del_init(&entry->age_link);
        cache.bytes -= CACHE_BLOCK_BYTES;
        if (entry->dirty)
            cache.dirty_bytes -= CACHE_BLOCK_BYTES;
        entry->stale = true;
    }
    spin_unlock(&cache.lock);
    put_entry(entry);
}

static uint32_t valid_bytes(block_device_t *disk, uint64_t offset)
{
    uint64_t remaining = disk->total_blocks * disk->block_size - offset;
    return remaining < CACHE_BLOCK_BYTES ? (uint32_t)remaining : CACHE_BLOCK_BYTES;
}

static int fill_entry(cache_entry_t *entry)
{
    uint32_t bytes = valid_bytes(entry->disk, entry->offset);
    uint32_t count = bytes / entry->disk->block_size;
    int ret = entry->disk->read(entry->disk,
                                entry->offset / entry->disk->block_size,
                                count, entry->data);
    if (ret == 0) {
        entry->valid = true;
        spin_lock(&cache.lock);
        cache.read_fill_blocks++;
        cache.read_fill_commands++;
        spin_unlock(&cache.lock);
    }
    return ret;
}

static block_device_t *oldest_dirty_disk(void)
{
    block_device_t *disk = NULL;
    spin_lock(&cache.lock);
    list_head_t *pos;
    list_for_each(pos, &cache.dirty) {
        cache_entry_t *entry = container_of(pos, cache_entry_t, age_link);
        if (__atomic_load_n(&entry->disk->state, __ATOMIC_ACQUIRE) !=
            BLOCK_ONLINE)
            continue;
        disk = entry->disk;
        block_get(disk);
        break;
    }
    spin_unlock(&cache.lock);
    return disk;
}

int block_cache_read(block_device_t *disk, uint64_t lba,
                     uint32_t count, void *buffer)
{
    uint64_t offset = lba * disk->block_size;
    uint64_t remaining = (uint64_t)count * disk->block_size;
    uint8_t *dst = buffer;
    uint64_t scratch_page = 0;
    uint8_t *scratch = NULL;
    bool tried_scratch = false;
    int result = 0;
    while (remaining) {
        uint64_t aligned = offset & ~(uint64_t)(CACHE_BLOCK_BYTES - 1);
        uint32_t in_block = (uint32_t)(offset - aligned);
        uint32_t length = CACHE_BLOCK_BYTES - in_block;
        if (length > remaining) length = (uint32_t)remaining;
        cache_entry_t *entry = get_entry(disk, aligned);
        if (!entry) {
            /* A full cache of pinned/dirty pages must not prevent reads. */
            uint8_t *single = kmalloc(CACHE_BLOCK_BYTES);
            if (!single) { result = OS_ERR_NO_MEMORY; break; }
            int ret = disk->read(disk, aligned / disk->block_size,
                                 valid_bytes(disk, aligned) / disk->block_size,
                                 single);
            if (ret == 0) memcpy(dst, single + in_block, length);
            kfree(single);
            if (ret < 0) { result = ret; break; }
        } else {
            if (!entry->valid && !in_block &&
                remaining >= 2 * CACHE_BLOCK_BYTES &&
                valid_bytes(disk, aligned) == CACHE_BLOCK_BYTES) {
                if (!tried_scratch) {
                    tried_scratch = true;
                    scratch_page = alloc_n_pages_4k(CACHE_IO_MAX_BLOCKS);
                    if (scratch_page)
                        scratch = easy_phy2linear(scratch_page);
                }
                if (scratch) {
                    /* Pin only one device-sized window. A full cache may
                     * still bypass admission through the single-block path. */
                    cache_entry_t *run[CACHE_IO_MAX_BLOCKS];
                    uint32_t run_count = 1;
                    run[0] = entry;
                    while (run_count < CACHE_IO_MAX_BLOCKS &&
                           remaining >= (uint64_t)(run_count + 1) *
                                        CACHE_BLOCK_BYTES &&
                           valid_bytes(disk, aligned +
                               (uint64_t)run_count * CACHE_BLOCK_BYTES) ==
                               CACHE_BLOCK_BYTES) {
                        cache_entry_t *next = get_entry(disk, aligned +
                            (uint64_t)run_count * CACHE_BLOCK_BYTES);
                        if (!next) break;
                        if (next->valid) {
                            put_entry(next);
                            break;
                        }
                        run[run_count++] = next;
                    }
                    if (run_count > 1) {
                        int ret = disk->read(disk, aligned / disk->block_size,
                            run_count * CACHE_BLOCK_BYTES / disk->block_size,
                            scratch);
                        if (ret < 0) {
                            for (uint32_t i = 0; i < run_count; i++)
                                discard_entry(run[i]);
                            result = ret;
                            break;
                        }
                        spin_lock(&cache.lock);
                        cache.read_fill_blocks += run_count;
                        cache.read_fill_commands++;
                        spin_unlock(&cache.lock);
                        for (uint32_t i = 0; i < run_count; i++) {
                            memcpy(run[i]->data,
                                   scratch + i * CACHE_BLOCK_BYTES,
                                   CACHE_BLOCK_BYTES);
                            run[i]->valid = true;
                            memcpy(dst + i * CACHE_BLOCK_BYTES, run[i]->data,
                                   CACHE_BLOCK_BYTES);
                            put_entry(run[i]);
                        }
                        uint32_t bytes = run_count * CACHE_BLOCK_BYTES;
                        offset += bytes;
                        dst += bytes;
                        remaining -= bytes;
                        continue;
                    }
                }
            }
            if (!entry->valid && fill_entry(entry) < 0) {
                discard_entry(entry);
                result = OS_ERR_IO;
                break;
            }
            memcpy(dst, entry->data + in_block, length);
            put_entry(entry);
        }
        offset += length;
        dst += length;
        remaining -= length;
    }
    if (scratch_page)
        free_n_pages_4k(CACHE_IO_MAX_BLOCKS, scratch_page);
    return result;
}

int block_cache_write(block_device_t *disk, uint64_t lba,
                      uint32_t count, const void *buffer)
{
    uint64_t offset = lba * disk->block_size;
    uint64_t remaining = (uint64_t)count * disk->block_size;
    const uint8_t *src = buffer;
    while (remaining) {
        if (__atomic_load_n(&disk->cache_error, __ATOMIC_ACQUIRE))
            return OS_ERR_IO;
        uint64_t aligned = offset & ~(uint64_t)(CACHE_BLOCK_BYTES - 1);
        uint32_t in_block = (uint32_t)(offset - aligned);
        uint32_t length = CACHE_BLOCK_BYTES - in_block;
        if (length > remaining) length = (uint32_t)remaining;
        cache_entry_t *entry = get_entry(disk, aligned);
        if (!entry) {
            block_device_t *pressure = oldest_dirty_disk();
            if (!pressure) return OS_ERR_NO_MEMORY;
            int ret = block_flush_disk(pressure);
            block_put(pressure);
            if (ret < 0) return ret;
            continue;
        }
        if (!entry->valid && (in_block || length != valid_bytes(disk, aligned)) &&
            fill_entry(entry) < 0) {
            discard_entry(entry);
            return OS_ERR_IO;
        }
        /* Reserve a dirty slot in the same critical section that checks the
         * limit. io_lock keeps readers and flushers out until the copy below
         * has completed; no data copy or device I/O runs with IRQs disabled. */
        spin_lock(&cache.lock);
        bool pressure = !entry->dirty &&
                        cache.dirty_bytes >= BLOCK_CACHE_DIRTY_LIMIT_BYTES;
        if (!pressure) {
            uint64_t now = hpet_time_ns();
            entry->last_gen = ++cache.generation;
            entry->last_dirty_ns = now;
            if (!entry->dirty) {
                entry->dirty = true;
                entry->first_gen = entry->last_gen;
                entry->first_dirty_ns = now;
                cache.dirty_bytes += CACHE_BLOCK_BYTES;
                list_move_tail(&entry->age_link, &cache.dirty);
            }
        }
        spin_unlock(&cache.lock);
        if (pressure) {
            put_entry(entry);
            block_device_t *target = oldest_dirty_disk();
            /* A concurrent flush may already have freed dirty space. */
            if (!target) continue;
            int ret = block_flush_disk(target);
            block_put(target);
            if (ret < 0) return ret;
            continue;
        }
        memcpy(entry->data + in_block, src, length);
        entry->valid = true;
        put_entry(entry);
        offset += length;
        src += length;
        remaining -= length;
    }
    return 0;
}

bool block_cache_has_dirty(block_device_t *disk)
{
    bool found = false;
    spin_lock(&cache.lock);
    list_head_t *pos;
    list_for_each(pos, &cache.dirty) {
        cache_entry_t *entry = container_of(pos, cache_entry_t, age_link);
        if (entry->disk == disk) { found = true; break; }
    }
    spin_unlock(&cache.lock);
    return found;
}

bool block_cache_range_dirty(block_device_t *disk, uint64_t lba,
                             uint32_t count)
{
    if (!count) return false;
    uint64_t start = (lba * disk->block_size) &
                     ~(uint64_t)(CACHE_BLOCK_BYTES - 1);
    uint64_t end = (lba + count) * disk->block_size;
    bool dirty = false;
    spin_lock(&cache.lock);
    if ((end - start) / CACHE_BLOCK_BYTES >
        cache.dirty_bytes / CACHE_BLOCK_BYTES) {
        list_head_t *pos;
        list_for_each(pos, &cache.dirty) {
            cache_entry_t *entry = container_of(pos, cache_entry_t, age_link);
            if (entry->disk == disk && entry->offset >= start &&
                entry->offset < end) { dirty = true; break; }
        }
    } else {
        for (uint64_t offset = start; offset < end;
             offset += CACHE_BLOCK_BYTES) {
            cache_entry_t *entry = find_locked(disk, offset);
            if (entry && entry->dirty) { dirty = true; break; }
        }
    }
    spin_unlock(&cache.lock);
    return dirty;
}

static void sort_dirty_batch(cache_entry_t **batch, uint32_t count)
{
    /* Selection keeps the age bound; ordering within that bounded set makes
     * adjacent ext2 data blocks share one device command. */
    for (uint32_t i = 1; i < count; i++) {
        cache_entry_t *entry = batch[i];
        uint32_t j = i;
        while (j && batch[j - 1]->offset > entry->offset) {
            batch[j] = batch[j - 1];
            j--;
        }
        batch[j] = entry;
    }
}

static int submit_dirty_batch(block_device_t *disk, cache_entry_t **batch,
                              uint32_t count, uint64_t target,
                              uint8_t *scratch)
{
    sort_dirty_batch(batch, count);
    for (uint32_t i = 0; i < count;) {
        cache_entry_t *run[CACHE_IO_MAX_BLOCKS];
        cache_entry_t *entry = batch[i];
        mutex_lock(&entry->io_lock);
        if (!entry->dirty || entry->first_gen > target) {
            put_entry(entry);
            i++;
            continue;
        }
        run[0] = entry;
        uint32_t run_count = 1;
        uint32_t bytes = valid_bytes(disk, entry->offset);
        while (scratch && run_count < CACHE_IO_MAX_BLOCKS &&
               i + run_count < count &&
               valid_bytes(disk, run[run_count - 1]->offset) ==
                   CACHE_BLOCK_BYTES) {
            cache_entry_t *next = batch[i + run_count];
            if (next->offset != run[run_count - 1]->offset +
                                CACHE_BLOCK_BYTES)
                break;
            mutex_lock(&next->io_lock);
            if (!next->dirty || next->first_gen > target) {
                mutex_unlock(&next->io_lock);
                break;
            }
            run[run_count++] = next;
            bytes += valid_bytes(disk, next->offset);
        }

        const uint8_t *data = entry->data;
        if (run_count > 1) {
            for (uint32_t j = 0; j < run_count; j++)
                memcpy(scratch + j * CACHE_BLOCK_BYTES, run[j]->data,
                       valid_bytes(disk, run[j]->offset));
            data = scratch;
        }
        read_lock(&disk->cache_gate);
        int ret = disk->write(disk, entry->offset / disk->block_size,
                              bytes / disk->block_size, data);
        __atomic_add_fetch(&disk->writes_completed, 1, __ATOMIC_SEQ_CST);
        read_unlock(&disk->cache_gate);
        if (ret < 0) {
            __atomic_store_n(&disk->cache_error, 1, __ATOMIC_RELEASE);
            spin_lock(&cache.lock);
            cache.writeback_errors++;
            spin_unlock(&cache.lock);
            for (uint32_t j = 0; j < run_count; j++)
                put_entry(run[j]);
            /* All selected entries were pinned, including those not sent. */
            for (uint32_t j = i + run_count; j < count; j++)
                unpin_entry(batch[j]);
            return OS_ERR_IO;
        }
        spin_lock(&cache.lock);
        cache.writeback_commands++;
        cache.writeback_blocks += run_count;
        for (uint32_t j = 0; j < run_count; j++) {
            run[j]->sent_gen = run[j]->last_gen;
            run[j]->pending = true;
        }
        spin_unlock(&cache.lock);
        for (uint32_t j = 0; j < run_count; j++)
            put_entry(run[j]);
        i += run_count;
    }
    return 0;
}

int block_cache_submit_dirty(block_device_t *disk)
{
    uint64_t scratch_page = 0;
    uint8_t *scratch = NULL;
    bool tried_scratch = false;
    spin_lock(&cache.lock);
    uint64_t target = cache.generation;
    uint64_t epoch = ++cache.flush_epoch;
    spin_unlock(&cache.lock);
    for (;;) {
        cache_entry_t *batch[CACHE_FLUSH_BATCH];
        uint32_t count = 0;
        spin_lock(&cache.lock);
        list_head_t *pos;
        list_for_each(pos, &cache.dirty) {
            cache_entry_t *current = container_of(pos, cache_entry_t,
                                                  age_link);
            if (current->disk == disk && current->first_gen <= target &&
                current->visit_epoch != epoch) {
                current->visit_epoch = epoch;
                current->refs++;
                batch[count++] = current;
                if (count == CACHE_FLUSH_BATCH) break;
            }
        }
        spin_unlock(&cache.lock);
        if (!count) break;
        if (count > 1 && !tried_scratch) {
            /* A page-aligned buffer holds one 32 KiB batch. If allocation
             * fails, continue with single-block writes. */
            tried_scratch = true;
            scratch_page = alloc_n_pages_4k(CACHE_IO_MAX_BLOCKS);
            if (scratch_page)
                scratch = easy_phy2linear(scratch_page);
        }
        if (submit_dirty_batch(disk, batch, count, target, scratch) < 0) {
            if (scratch_page)
                free_n_pages_4k(CACHE_IO_MAX_BLOCKS, scratch_page);
            return OS_ERR_IO;
        }
    }
    if (scratch_page)
        free_n_pages_4k(CACHE_IO_MAX_BLOCKS, scratch_page);
    return 0;
}

void block_cache_finish_flush(block_device_t *disk, bool success)
{
    /* Only the disk flush mutex owner calls this. A writer may modify an
     * entry after its DMA completes; that entry remains dirty for the next
     * generation, while its earlier contents have been made durable. */
    for (;;) {
        cache_entry_t *batch[CACHE_FLUSH_BATCH];
        uint32_t count = 0;
        spin_lock(&cache.lock);
        list_head_t *pos;
        list_for_each(pos, &cache.dirty) {
            cache_entry_t *current = container_of(pos, cache_entry_t,
                                                  age_link);
            if (current->disk == disk && current->pending) {
                current->pending = false;
                current->refs++;
                batch[count++] = current;
                if (count == CACHE_FLUSH_BATCH) break;
            }
        }
        spin_unlock(&cache.lock);
        if (!count) break;
        for (uint32_t i = 0; i < count; i++) {
            cache_entry_t *entry = batch[i];
            mutex_lock(&entry->io_lock);
            if (success && entry->dirty) {
                spin_lock(&cache.lock);
                if (entry->last_gen == entry->sent_gen) {
                    entry->dirty = false;
                    cache.dirty_bytes -= CACHE_BLOCK_BYTES;
                    list_move_tail(&entry->age_link, &cache.clean);
                } else {
                    entry->first_gen = entry->last_gen;
                    entry->first_dirty_ns = entry->last_dirty_ns;
                    list_move_tail(&entry->age_link, &cache.dirty);
                }
                spin_unlock(&cache.lock);
            }
            put_entry(entry);
        }
    }
    if (!success) {
        if (block_cache_has_dirty(disk)) {
            spin_lock(&cache.lock);
            cache.writeback_errors++;
            spin_unlock(&cache.lock);
        }
        __atomic_store_n(&disk->cache_error, 1, __ATOMIC_RELEASE);
    } else if (!block_cache_has_dirty(disk)) {
        __atomic_store_n(&disk->cache_error, 0, __ATOMIC_RELEASE);
    }
}

void block_cache_invalidate(block_device_t *disk, uint64_t lba,
                            uint32_t count)
{
    uint64_t start = lba * disk->block_size;
    uint64_t end = start + (uint64_t)count * disk->block_size;
    start &= ~(uint64_t)(CACHE_BLOCK_BYTES - 1);
    for (uint64_t offset = start; offset < end; offset += CACHE_BLOCK_BYTES) {
        cache_entry_t *entry;
        spin_lock(&cache.lock);
        entry = find_locked(disk, offset);
        if (entry && !entry->dirty) {
            list_del_init(&entry->hash_link);
            list_del_init(&entry->age_link);
            cache.bytes -= CACHE_BLOCK_BYTES;
            entry->stale = true;
        } else {
            entry = NULL;
        }
        bool free_now = entry && entry->refs == 0;
        spin_unlock(&cache.lock);
        if (free_now) free_entry(entry);
    }
}

uint64_t block_cache_forget_disk(block_device_t *disk)
{
    /* The disk is offline and all admitted cache I/O has drained. Dirty
     * entries on an unexpectedly removed USB disk cannot be written back. */
    uint64_t lost = 0;
    for (uint32_t i = 0; i < CACHE_HASH_BUCKETS; i++) {
        for (;;) {
            cache_entry_t *entry = NULL;
            spin_lock(&cache.lock);
            list_head_t *pos;
            list_for_each(pos, &cache.hash[i]) {
                cache_entry_t *current = container_of(pos, cache_entry_t,
                                                      hash_link);
                if (current->disk == disk) {
                    entry = current;
                    list_del_init(&entry->hash_link);
                    list_del_init(&entry->age_link);
                    cache.bytes -= CACHE_BLOCK_BYTES;
                    if (entry->dirty) {
                        cache.dirty_bytes -= CACHE_BLOCK_BYTES;
                        lost++;
                    }
                    entry->stale = true;
                    break;
                }
            }
            bool free_now = entry && entry->refs == 0;
            spin_unlock(&cache.lock);
            if (!entry) break;
            if (free_now) free_entry(entry);
        }
    }
    return lost;
}

void block_cache_worker(void)
{
    for (;;) {
        (void)sys_sleep_ms(1000);
        (void)file_cache_flush_all(true);
        if (mode != BLOCK_CACHE_WRITEBACK) continue;
        block_device_t *disk = NULL;
        spin_lock(&cache.lock);
        uint64_t now = hpet_time_ns();
        list_head_t *pos;
        list_for_each(pos, &cache.dirty) {
            cache_entry_t *entry = container_of(pos, cache_entry_t, age_link);
            if (now - entry->first_dirty_ns < BLOCK_CACHE_DIRTY_AGE_NS)
                break;
            /* A failed disk needs an explicit sync retry. Do not issue one
             * timed-out DMA every worker tick or starve another disk. */
            if (!__atomic_load_n(&entry->disk->cache_error,
                                 __ATOMIC_ACQUIRE) &&
                __atomic_load_n(&entry->disk->state,
                                __ATOMIC_ACQUIRE) == BLOCK_ONLINE) {
                disk = entry->disk;
                block_get(disk);
                break;
            }
        }
        spin_unlock(&cache.lock);
        if (disk) {
            (void)block_flush_disk(disk);
            block_put(disk);
        }
    }
}
