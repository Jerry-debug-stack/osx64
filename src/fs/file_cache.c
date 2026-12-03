#include "fs/file_cache.h"
#include "fs/ext2.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "mm/mmap.h"
#include "lib/irq_event.h"
#include "task.h"

int sys_sleep_ms(uint32_t milliseconds);

#define FILE_PAGE_BYTES 4096U
#define FILE_READ_AHEAD_PAGES 8U
#define FILE_WRITEBACK_BATCH_PAGES 16U
#define FILE_CACHE_DEFAULT_LIMIT (64ULL * 1024 * 1024)
#define FILE_CACHE_DEFAULT_SINGLE (16ULL * 1024 * 1024)
#define FILE_CACHE_MIN_LIMIT (64ULL * 1024)
#define FILE_CACHE_MIN_SINGLE (16ULL * 1024)
#define FILE_CACHE_DIRTY_AGE_NS (5ULL * 1000 * 1000 * 1000)

struct file_page {
    /* File identity, storage and list membership. */
    inode_t *inode;
    uint64_t index;
    uint8_t *data;
    list_head_t inode_link;
    list_head_t lru_link;
    unsigned pins;

    /* Dirty and writeback generations. */
    uint64_t generation;
    uint64_t first_dirty_ns;
    uint64_t visit_epoch;
    uint64_t resize_epoch;
    uint64_t writeback_epoch;

    /* Concurrent loading, mapping writes and snapshot freeze. */
    bool loading;
    bool dirty;
    bool frozen;
    unsigned kernel_writers;
    irq_event_t changed;
};

typedef struct file_cache {
    /* Owned inode and its resident-page list. */
    inode_t *inode;
    list_head_t pages;
    list_head_t list;
    uint64_t page_count;

    /* Offline discard state. */
    uint64_t discard_epoch;
    bool orphan;
} file_cache_t;

static spinlock_t cache_lock;
static mutex_t flush_lock;
static list_head_t cache_list;
static list_head_t page_lru;
static uint64_t cache_limit = FILE_CACHE_DEFAULT_LIMIT;
static uint64_t cache_single = FILE_CACHE_DEFAULT_SINGLE;
static uint64_t cache_bytes, cache_files, cache_hits, cache_misses;
static uint64_t cache_bypass_budget, cache_bypass_large;
static uint64_t cache_load_failures, cache_invalidations;
static uint64_t flush_epoch;
static uint64_t discard_epoch;
static uint64_t resize_epoch;
static uint64_t writeback_epoch;

static bool cache_eligible(const inode_t *inode)
{
    return inode && inode->sb && inode->sb->fs_type == PARTITION_LINUX && S_ISREG(inode->mode);
}

static file_page_t *find_page(file_cache_t *cache, uint64_t index)
{
    list_head_t *pos;
    list_for_each(pos, &cache->pages)
    {
        file_page_t *page = container_of(pos, file_page_t, inode_link);
        if (page->index == index)
            return page;
    }
    return NULL;
}

static void free_page(file_page_t *page)
{
    kfree(page->data);
    kfree(page);
}

static void unlink_page(file_cache_t *cache, file_page_t *page)
{
    list_del_init(&page->inode_link);
    list_del_init(&page->lru_link);
    cache->page_count--;
    cache_bytes -= FILE_PAGE_BYTES;
}

static file_page_t *evict_clean(file_cache_t *preferred)
{
    list_head_t *pos;
    list_for_each(pos, &page_lru)
    {
        file_page_t *page = container_of(pos, file_page_t, lru_link);
        if (preferred && page->inode != preferred->inode)
            continue;
        if (page->loading || page->dirty || page->pins)
            continue;
        unlink_page(page->inode->data_cache, page);
        cache_invalidations++;
        return page;
    }
    return NULL;
}

/* A sequential miss is read as one ext2 window, then offered to the cache.
 * Another reader may have installed a page meanwhile; never replace it. */
static void cache_read_ahead(inode_t *inode, uint64_t first, const uint8_t *window, size_t length)
{
    for (unsigned i = 1; i < FILE_READ_AHEAD_PAGES; i++) {
        size_t from = (size_t)i * FILE_PAGE_BYTES;
        if (from >= length)
            break;
        file_page_t *page = kmalloc(sizeof(*page));
        uint8_t *data = kmalloc(FILE_PAGE_BYTES);
        if (!page || !data) {
            if (page)
                kfree(page);
            if (data)
                kfree(data);
            break;
        }
        memset(page, 0, sizeof(*page));
        memset(data, 0, FILE_PAGE_BYTES);
        size_t take = length - from;
        if (take > FILE_PAGE_BYTES)
            take = FILE_PAGE_BYTES;
        memcpy(data, window + from, take);
        page->inode = inode;
        page->index = first + i;
        page->data = data;
        INIT_LIST_HEAD(&page->inode_link);
        INIT_LIST_HEAD(&page->lru_link);
        irq_event_init(&page->changed);

        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        bool room = cache && !find_page(cache, page->index) &&
                    cache->page_count * FILE_PAGE_BYTES < cache_single &&
                    cache_bytes + FILE_PAGE_BYTES <= cache_limit;
        if (room) {
            list_add_tail(&page->inode_link, &cache->pages);
            list_add_tail(&page->lru_link, &page_lru);
            cache->page_count++;
            cache_bytes += FILE_PAGE_BYTES;
        }
        spin_unlock(&cache_lock);
        if (!room)
            free_page(page);
    }
}

int file_cache_init(void)
{
    spin_lock_init(&cache_lock);
    mutex_init(&flush_lock);
    INIT_LIST_HEAD(&cache_list);
    INIT_LIST_HEAD(&page_lru);
    return 0;
}

void file_cache_get_limits(uint64_t *limit, uint64_t *single_file)
{
    spin_lock(&cache_lock);
    if (limit)
        *limit = cache_limit;
    if (single_file)
        *single_file = cache_single;
    spin_unlock(&cache_lock);
}

int file_cache_set_limits(uint64_t limit, uint64_t single_file)
{
    if (limit < FILE_CACHE_MIN_LIMIT || single_file < FILE_CACHE_MIN_SINGLE)
        return OS_ERR_INVALID;
    spin_lock(&cache_lock);
    cache_limit = limit;
    cache_single = single_file;
    spin_unlock(&cache_lock);
    return 0;
}

void file_cache_get_stats(uint64_t *bytes, uint64_t *files, uint64_t *hits, uint64_t *misses,
                          uint64_t *bypass_budget, uint64_t *bypass_large, uint64_t *load_failures,
                          uint64_t *invalidations)
{
    spin_lock(&cache_lock);
    if (bytes)
        *bytes = cache_bytes;
    if (files)
        *files = cache_files;
    if (hits)
        *hits = cache_hits;
    if (misses)
        *misses = cache_misses;
    if (bypass_budget)
        *bypass_budget = cache_bypass_budget;
    if (bypass_large)
        *bypass_large = cache_bypass_large;
    if (load_failures)
        *load_failures = cache_load_failures;
    if (invalidations)
        *invalidations = cache_invalidations;
    spin_unlock(&cache_lock);
}

/* The caller owns an inode reference and its metadata lock. A page's pin
 * prevents eviction while the caller copies; the inode lock excludes normal
 * writes and truncate during the copy. */
static int get_page(struct file *file, uint64_t index, unsigned read_ahead, file_page_t **out)
{
    inode_t *inode = file->inode;
    for (;;) {
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        file_page_t *page = cache ? find_page(cache, index) : NULL;
        if (page) {
            if (page->loading) {
                spin_unlock(&cache_lock);
                (void)sys_sleep_ms(1);
                continue;
            }
            page->pins++;
            list_move_tail(&page->lru_link, &page_lru);
            cache_hits++;
            spin_unlock(&cache_lock);
            *out = page;
            return 0;
        }
        spin_unlock(&cache_lock);

        file_cache_t *fresh_cache = kmalloc(sizeof(*fresh_cache));
        file_page_t *fresh = kmalloc(sizeof(*fresh));
        uint8_t *data = kmalloc(FILE_PAGE_BYTES);
        if (!fresh_cache || !fresh || !data) {
            if (fresh_cache)
                kfree(fresh_cache);
            if (fresh)
                kfree(fresh);
            if (data)
                kfree(data);
            return OS_ERR_NO_MEMORY;
        }
        memset(fresh_cache, 0, sizeof(*fresh_cache));
        memset(fresh, 0, sizeof(*fresh));
        memset(data, 0, FILE_PAGE_BYTES);
        INIT_LIST_HEAD(&fresh_cache->pages);
        INIT_LIST_HEAD(&fresh_cache->list);
        INIT_LIST_HEAD(&fresh->inode_link);
        INIT_LIST_HEAD(&fresh->lru_link);
        irq_event_init(&fresh->changed);
        fresh->inode = inode;
        fresh->index = index;
        fresh->data = data;
        fresh->loading = true;
        fresh->pins = 1;

        list_head_t garbage;
        INIT_LIST_HEAD(&garbage);
        spin_lock(&cache_lock);
        cache = inode->data_cache;
        if (cache && find_page(cache, index)) {
            spin_unlock(&cache_lock);
            free_page(fresh);
            kfree(fresh_cache);
            continue;
        }
        while (cache && cache->page_count * FILE_PAGE_BYTES >= cache_single) {
            file_page_t *discard = evict_clean(cache);
            if (!discard)
                break;
            list_add_tail(&discard->inode_link, &garbage);
        }
        while (cache_bytes + FILE_PAGE_BYTES > cache_limit) {
            file_page_t *discard = evict_clean(NULL);
            if (!discard)
                break;
            list_add_tail(&discard->inode_link, &garbage);
        }
        if ((cache && cache->page_count * FILE_PAGE_BYTES >= cache_single) ||
            cache_bytes + FILE_PAGE_BYTES > cache_limit) {
            cache_bypass_budget++;
            spin_unlock(&cache_lock);
            while (!list_empty(&garbage)) {
                file_page_t *discard = list_first_entry(&garbage, file_page_t, inode_link);
                list_del_init(&discard->inode_link);
                free_page(discard);
            }
            free_page(fresh);
            kfree(fresh_cache);
            return OS_ERR_AGAIN;
        }
        if (!cache) {
            cache = fresh_cache;
            fresh_cache = NULL;
            cache->inode = inode;
            inode->data_cache = cache;
            list_add_tail(&cache->list, &cache_list);
            cache_files++;
        }
        list_add_tail(&fresh->inode_link, &cache->pages);
        list_add_tail(&fresh->lru_link, &page_lru);
        cache->page_count++;
        cache_bytes += FILE_PAGE_BYTES;
        cache_misses++;
        spin_unlock(&cache_lock);
        while (!list_empty(&garbage)) {
            file_page_t *discard = list_first_entry(&garbage, file_page_t, inode_link);
            list_del_init(&discard->inode_link);
            free_page(discard);
        }
        if (fresh_cache)
            kfree(fresh_cache);

        uint64_t start = index * FILE_PAGE_BYTES;
        size_t need =
            start < inode->size
                ? (inode->size - start < FILE_PAGE_BYTES ? inode->size - start : FILE_PAGE_BYTES)
                : 0;
        int error = 0;
        uint8_t *window = NULL;
        size_t window_bytes = 0;
        if (need) {
            int64_t offset = (int64_t)start;
            size_t available = inode->size - start;
            if (read_ahead > FILE_READ_AHEAD_PAGES)
                read_ahead = FILE_READ_AHEAD_PAGES;
            window_bytes =
                available < read_ahead * FILE_PAGE_BYTES ? available : read_ahead * FILE_PAGE_BYTES;
            if (window_bytes > FILE_PAGE_BYTES)
                window = kmalloc(window_bytes);
            ssize_t got = -1;
            if (window) {
                got = file->file_ops->read(file, (char *)window, window_bytes, &offset);
                if (got == (ssize_t)window_bytes)
                    memcpy(data, window, need);
                else {
                    kfree(window);
                    window = NULL;
                    offset = (int64_t)start;
                }
            }
            if (!window)
                got = file->file_ops->read(file, (char *)data, need, &offset);
            if (got < 0)
                error = (int)got;
            else if ((size_t)got != (window ? window_bytes : need))
                error = OS_ERR_IO;
        }
        spin_lock(&cache_lock);
        fresh->loading = false;
        if (error) {
            unlink_page(cache, fresh);
            cache_load_failures++;
        }
        spin_unlock(&cache_lock);
        if (error) {
            if (window)
                kfree(window);
            free_page(fresh);
            return error;
        }
        if (window) {
            cache_read_ahead(inode, index, window, window_bytes);
            kfree(window);
        }
        *out = fresh;
        return 0;
    }
}

void file_cache_unpin_page(file_page_t *page)
{
    if (!page)
        return;
    spin_lock(&cache_lock);
    page->pins--;
    spin_unlock(&cache_lock);
}

void file_cache_retain_page(file_page_t *page)
{
    spin_lock(&cache_lock);
    page->pins++;
    spin_unlock(&cache_lock);
}

int file_cache_pin_page(struct file *file, uint64_t index, file_page_t **page)
{
    if (!page || !cache_eligible(file ? file->inode : NULL))
        return OS_ERR_INVALID;
    return get_page(file, index, 1, page);
}

void *file_cache_page_data(file_page_t *page)
{
    return page ? page->data : NULL;
}

int file_cache_page_fault_write(file_page_t *page, uint64_t *pte)
{
    spin_lock(&cache_lock);
    if (page->frozen) {
        spin_unlock(&cache_lock);
        return OS_ERR_AGAIN;
    }
    if (!page->dirty)
        page->first_dirty_ns = hpet_time_ns();
    page->dirty = true;
    page->generation++;
    __atomic_fetch_or(pte, PAGE_WRITABLE, __ATOMIC_RELEASE);
    spin_unlock(&cache_lock);
    return 0;
}

int file_cache_page_write_begin(file_page_t *page)
{
    spin_lock(&cache_lock);
    if (page->frozen) {
        spin_unlock(&cache_lock);
        return OS_ERR_AGAIN;
    }
    page->kernel_writers++;
    if (!page->dirty)
        page->first_dirty_ns = hpet_time_ns();
    page->dirty = true;
    page->generation++;
    spin_unlock(&cache_lock);
    return 0;
}

void file_cache_page_write_end(file_page_t *page)
{
    spin_lock(&cache_lock);
    page->kernel_writers--;
    bool idle = !page->kernel_writers;
    spin_unlock(&cache_lock);
    if (idle)
        irq_event_signal(&page->changed);
}

void file_cache_page_wait_thaw(file_page_t *page)
{
    uint64_t seen = irq_event_sequence(&page->changed);
    for (;;) {
        spin_lock(&cache_lock);
        bool frozen = page->frozen;
        spin_unlock(&cache_lock);
        if (!frozen)
            return;
        irq_event_wait(&page->changed, &seen);
    }
}

void file_cache_page_freeze(file_page_t *page)
{
    spin_lock(&cache_lock);
    page->frozen = true;
    spin_unlock(&cache_lock);
}

void file_cache_page_wait_writers(file_page_t *page)
{
    uint64_t seen = irq_event_sequence(&page->changed);
    for (;;) {
        spin_lock(&cache_lock);
        unsigned active = page->kernel_writers;
        spin_unlock(&cache_lock);
        if (!active)
            return;
        irq_event_wait(&page->changed, &seen);
    }
}

void file_cache_page_thaw(file_page_t *page)
{
    spin_lock(&cache_lock);
    page->frozen = false;
    spin_unlock(&cache_lock);
    irq_event_signal(&page->changed);
}

/* Called with inode data/meta locks. Mapped writers are frozen by the VMA
 * layer; unpinned readers and cache fills cannot pass the metadata lock. */
void file_cache_resize(inode_t *inode, uint64_t old_size, uint64_t new_size)
{
    spin_lock(&cache_lock);
    uint64_t epoch = ++resize_epoch;
    spin_unlock(&cache_lock);
    for (;;) {
        file_page_t *page = NULL;
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        if (cache) {
            list_head_t *pos;
            list_for_each(pos, &cache->pages)
            {
                file_page_t *candidate = container_of(pos, file_page_t, inode_link);
                if (candidate->resize_epoch == epoch || !candidate->pins)
                    continue;
                candidate->resize_epoch = epoch;
                candidate->pins++;
                page = candidate;
                break;
            }
        }
        spin_unlock(&cache_lock);
        if (!page)
            break;
        uint64_t start = page->index * FILE_PAGE_BYTES;
        uint64_t end = start + FILE_PAGE_BYTES;
        if (new_size < old_size) {
            if (end > new_size) {
                size_t from = new_size > start ? new_size - start : 0;
                memset(page->data + from, 0, FILE_PAGE_BYTES - from);
                if (start >= new_size) {
                    spin_lock(&cache_lock);
                    page->dirty = false;
                    spin_unlock(&cache_lock);
                }
            }
        } else if (new_size > old_size && end > old_size && start < new_size) {
            size_t from = old_size > start ? old_size - start : 0;
            size_t to = new_size < end ? new_size - start : FILE_PAGE_BYTES;
            memset(page->data + from, 0, to - from);
            spin_lock(&cache_lock);
            if (!page->dirty)
                page->first_dirty_ns = hpet_time_ns();
            page->dirty = true;
            page->generation++;
            spin_unlock(&cache_lock);
        }
        file_cache_unpin_page(page);
    }
}

ssize_t file_cache_read(struct file *file, char *buf, size_t count, bool *handled)
{
    if (handled)
        *handled = cache_eligible(file ? file->inode : NULL);
    if (!file || !cache_eligible(file->inode))
        return OS_ERR_UNSUPPORTED;
    uint64_t start = file->pos;
    if (start >= file->inode->size || !count)
        return 0;
    if (count > file->inode->size - start)
        count = file->inode->size - start;
    size_t done = 0;
    while (done < count) {
        uint64_t at = start + done;
        file_page_t *page;
        unsigned ahead =
            (count - done + at % FILE_PAGE_BYTES + FILE_PAGE_BYTES - 1) / FILE_PAGE_BYTES;
        int error = get_page(file, at / FILE_PAGE_BYTES, ahead, &page);
        if (error < 0) {
            file->pos += done;
            return done ? (ssize_t)done : error;
        }
        size_t offset = at % FILE_PAGE_BYTES;
        size_t take = FILE_PAGE_BYTES - offset;
        if (take > count - done)
            take = count - done;
        memcpy(buf + done, page->data + offset, take);
        file_cache_unpin_page(page);
        done += take;
    }
    file->pos += done;
    return (ssize_t)done;
}

ssize_t file_cache_write(struct file *file, uint64_t offset, const char *buf, size_t count)
{
    if (!cache_eligible(file ? file->inode : NULL))
        return OS_ERR_UNSUPPORTED;
    size_t done = 0;
    while (done < count) {
        uint64_t at = offset + done;
        file_page_t *page;
        int error = get_page(file, at / FILE_PAGE_BYTES, 1, &page);
        if (error < 0)
            return done ? (ssize_t)done : error;
        size_t in_page = at % FILE_PAGE_BYTES;
        size_t take = FILE_PAGE_BYTES - in_page;
        if (take > count - done)
            take = count - done;
        memcpy(page->data + in_page, buf + done, take);
        spin_lock(&cache_lock);
        if (!page->dirty)
            page->first_dirty_ns = hpet_time_ns();
        page->dirty = true;
        page->generation++;
        spin_unlock(&cache_lock);
        file_cache_unpin_page(page);
        done += take;
    }
    return (ssize_t)done;
}

/* i_data_lock and i_meta_lock must be held for a live inode. The inode's
 * final release has exclusive ownership and calls this without either lock. */
int file_cache_flush_inode_locked(inode_t *inode)
{
    if (!cache_eligible(inode))
        return 0;
    spin_lock(&cache_lock);
    uint64_t epoch = ++writeback_epoch;
    spin_unlock(&cache_lock);
    int first_error = 0;
    for (;;) {
        file_page_t *pages[FILE_WRITEBACK_BATCH_PAGES];
        void *snapshots[FILE_WRITEBACK_BATCH_PAGES];
        uint64_t generations[FILE_WRITEBACK_BATCH_PAGES];
        size_t selected = 0;
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        if (cache) {
            list_head_t *pos;
            list_for_each(pos, &cache->pages)
            {
                file_page_t *candidate = container_of(pos, file_page_t, inode_link);
                if (!candidate->dirty || candidate->loading || candidate->writeback_epoch == epoch)
                    continue;
                pages[selected] = candidate;
                candidate->pins++;
                candidate->writeback_epoch = epoch;
                generations[selected] = candidate->generation;
                if (++selected == FILE_WRITEBACK_BATCH_PAGES)
                    break;
            }
        }
        spin_unlock(&cache_lock);
        if (!selected)
            return first_error;
        size_t allocated = 0;
        for (; allocated < selected; allocated++) {
            snapshots[allocated] = kmalloc(FILE_PAGE_BYTES);
            if (!snapshots[allocated])
                break;
        }
        if (allocated != selected) {
            for (size_t i = 0; i < allocated; i++)
                kfree(snapshots[i]);
            for (size_t i = 0; i < selected; i++)
                file_cache_unpin_page(pages[i]);
            return first_error ? first_error : OS_ERR_NO_MEMORY;
        }
        int snapshot_result = vm_shared_snapshot_batch(pages, snapshots, selected);
        for (size_t i = 0; i < selected; i++) {
            uint64_t offset = pages[i]->index * FILE_PAGE_BYTES;
            size_t length = offset < inode->size
                                ? (inode->size - offset < FILE_PAGE_BYTES ? inode->size - offset
                                                                          : FILE_PAGE_BYTES)
                                : 0;
            int result = snapshot_result;
            if (result >= 0 && length)
                result = ext2_cached_page_writeback(inode, offset, snapshots[i], length);
            spin_lock(&cache_lock);
            if (result >= 0 && generations[i] == pages[i]->generation)
                pages[i]->dirty = false;
            pages[i]->pins--;
            spin_unlock(&cache_lock);
            if (result < 0 && !first_error)
                first_error = result;
            kfree(snapshots[i]);
        }
    }
}

int file_cache_flush_inode(inode_t *inode)
{
    if (!cache_eligible(inode))
        return 0;
    mutex_lock(&inode->i_data_lock);
    write_lock(&inode->i_meta_lock);
    int result = file_cache_flush_inode_locked(inode);
    write_unlock(&inode->i_meta_lock);
    mutex_unlock(&inode->i_data_lock);
    return result;
}

static bool pin_live_inode(inode_t *inode)
{
    int count = atomic_read(&inode->refcount);
    while (count > 0) {
        int old = atomic_cmpxchg(&inode->refcount, count, count + 1);
        if (old == count)
            return true;
        count = old;
    }
    return false;
}

static int flush_pages(super_block_t *only, bool aged_only)
{
    /* Epoch marks belong to one traversal. Two concurrent traversals could
     * otherwise overwrite each other's marks and retry the same inode. */
    mutex_lock(&flush_lock);
    spin_lock(&cache_lock);
    uint64_t epoch = ++flush_epoch;
    spin_unlock(&cache_lock);
    int error = 0;
    for (;;) {
        inode_t *inode = NULL;
        spin_lock(&cache_lock);
        uint64_t now = hpet_time_ns();
        list_head_t *pos;
        list_for_each(pos, &page_lru)
        {
            file_page_t *page = container_of(pos, file_page_t, lru_link);
            if ((only && page->inode->sb != only) || !page->dirty || page->loading ||
                page->visit_epoch == epoch ||
                (aged_only && now - page->first_dirty_ns < FILE_CACHE_DIRTY_AGE_NS))
                continue;
            page->visit_epoch = epoch;
            if (pin_live_inode(page->inode)) {
                inode = page->inode;
                file_cache_t *cache = inode->data_cache;
                if (cache) {
                    list_head_t *other;
                    list_for_each(other, &cache->pages)
                    {
                        file_page_t *member = container_of(other, file_page_t, inode_link);
                        member->visit_epoch = epoch;
                    }
                }
                break;
            }
        }
        spin_unlock(&cache_lock);
        if (!inode)
            break;
        int result = file_cache_flush_inode(inode);
        if (result < 0)
            error = OS_ERR_IO;
        /* An orphan owns one extra reference and a superblock reference
         * until a later successful writeback releases its dirty pages. */
        bool release_orphan = false;
        super_block_t *sb = NULL;
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        if (result >= 0 && cache && cache->orphan) {
            cache->orphan = false;
            release_orphan = true;
            sb = inode->sb;
        }
        spin_unlock(&cache_lock);
        if (release_orphan)
            inode_put(inode);
        inode_put(inode);
        if (release_orphan)
            sb_put(sb);
    }
    mutex_unlock(&flush_lock);
    return error;
}

int file_cache_flush_all(bool aged_only)
{
    return flush_pages(NULL, aged_only);
}

int file_cache_flush_super(super_block_t *sb)
{
    return flush_pages(sb, false);
}

void file_cache_invalidate(inode_t *inode)
{
    if (!inode)
        return;
    list_head_t garbage;
    INIT_LIST_HEAD(&garbage);
    file_cache_t *cache;
    spin_lock(&cache_lock);
    cache = inode->data_cache;
    if (cache) {
        list_head_t *pos, *next;
        list_for_each_safe(pos, next, &cache->pages)
        {
            file_page_t *page = container_of(pos, file_page_t, inode_link);
            if (page->pins)
                continue;
            unlink_page(cache, page);
            list_add_tail(&page->inode_link, &garbage);
            cache_invalidations++;
        }
        if (!cache->page_count) {
            inode->data_cache = NULL;
            list_del_init(&cache->list);
            cache_files--;
        } else
            cache = NULL;
    }
    spin_unlock(&cache_lock);
    while (!list_empty(&garbage)) {
        file_page_t *page = list_first_entry(&garbage, file_page_t, inode_link);
        list_del_init(&page->inode_link);
        free_page(page);
    }
    if (cache)
        kfree(cache);
}

uint64_t file_cache_discard_offline_disk(block_device_t *disk)
{
    if (!disk || !disk->removable_usb ||
        __atomic_load_n(&disk->state, __ATOMIC_ACQUIRE) != BLOCK_OFFLINE)
        return 0;
    uint64_t discarded = 0;
    /* An unmount may destroy the superblock after dropping its last dentry.
     * Keep that namespace stable while taking temporary inode references. */
    read_lock(&vfs_mgr.mount_lock);
    mutex_lock(&flush_lock);
    spin_lock(&cache_lock);
    uint64_t epoch = ++discard_epoch;
    spin_unlock(&cache_lock);
    for (;;) {
        inode_t *inode = NULL;
        spin_lock(&cache_lock);
        list_head_t *pos;
        list_for_each(pos, &cache_list)
        {
            file_cache_t *cache = container_of(pos, file_cache_t, list);
            if (cache->discard_epoch == epoch || !cache->inode->sb || !cache->inode->sb->part ||
                cache->inode->sb->part->parent != disk)
                continue;
            cache->discard_epoch = epoch;
            if (pin_live_inode(cache->inode)) {
                inode = cache->inode;
                break;
            }
        }
        spin_unlock(&cache_lock);
        if (!inode)
            break;

        mutex_lock(&inode->i_data_lock);
        write_lock(&inode->i_meta_lock);
        bool orphan = false;
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        if (cache) {
            orphan = cache->orphan;
            list_head_t *page_pos;
            list_for_each(page_pos, &cache->pages)
            {
                file_page_t *page = container_of(page_pos, file_page_t, inode_link);
                if (page->dirty && !page->pins)
                    discarded++;
            }
        }
        spin_unlock(&cache_lock);
        file_cache_invalidate(inode); /* Mapped pages stay pinned. */
        bool empty = inode->data_cache == NULL;
        write_unlock(&inode->i_meta_lock);
        mutex_unlock(&inode->i_data_lock);

        super_block_t *sb = inode->sb;
        if (orphan && empty)
            inode_put(inode); /* Orphan's reference. */
        inode_put(inode);     /* Traversal reference. */
        if (orphan && empty)
            sb_put(sb);
    }
    mutex_unlock(&flush_lock);
    read_unlock(&vfs_mgr.mount_lock);
    return discarded;
}

void file_cache_inode_release(inode_t *inode)
{
    if (!inode->data_cache)
        return;
    /* A permanently removed disk can never satisfy a writeback retry.
     * Keeping this inode as an orphan would also pin its old superblock. */
    if (inode->sb && inode->sb->part && inode->sb->part->parent &&
        inode->sb->part->parent->removable_usb &&
        __atomic_load_n(&inode->sb->part->parent->state, __ATOMIC_ACQUIRE) == BLOCK_OFFLINE) {
        file_cache_invalidate(inode);
        return;
    }
    if (file_cache_flush_inode_locked(inode) < 0) {
        spin_lock(&cache_lock);
        file_cache_t *cache = inode->data_cache;
        if (cache && !cache->orphan) {
            cache->orphan = true;
            sb_get(inode->sb);
            atomic_set(&inode->refcount, 1);
        }
        spin_unlock(&cache_lock);
        return;
    }
    file_cache_invalidate(inode);
}

void file_cache_invalidate_all(void)
{
    (void)file_cache_flush_all(false);
    for (;;) {
        file_page_t *page;
        spin_lock(&cache_lock);
        page = evict_clean(NULL);
        spin_unlock(&cache_lock);
        if (!page)
            break;
        free_page(page);
    }
}
