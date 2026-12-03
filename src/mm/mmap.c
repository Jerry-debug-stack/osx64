#include "const.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "mm/tlb_transaction.h"
#include "mm/page_pool.h"
#include "fs/file_cache.h"
#include "task.h"
#include "lib/string.h"
#include "uconst.h"
#include "uerror.h"
#include "protect.h"
#include "lib/io.h"

#define VM_PAGE_SIZE 4096ULL

typedef struct vm_shared_mapping {
    struct vm_shared_mapping *next;

    /* Pinned file and mount remain valid for the mapping lifetime. */
    inode_t *inode;
    super_block_t *sb;

    /* Address-space span and the corresponding file offset. */
    uint64_t cr3;
    uint64_t start;
    uint64_t file_offset;
    size_t count;
    unsigned refs;       /* VMA fragments after munmap splits. */
    file_page_t **pages; /* One pin per non-NULL slot. */
} vm_shared_mapping_t;

static mutex_t mapping_lock;
static vm_shared_mapping_t *mapping_list;

static uint64_t shared_size(const vm_shared_mapping_t *mapping)
{
    return __atomic_load_n(&mapping->inode->size, __ATOMIC_ACQUIRE);
}

void vm_init(void)
{
    mutex_init(&mapping_lock);
}
void vm_fork_lock(void)
{
    mutex_lock(&mapping_lock);
}
void vm_fork_unlock(void)
{
    mutex_unlock(&mapping_lock);
}

static void shared_unlink(vm_shared_mapping_t *mapping)
{
    vm_shared_mapping_t **slot = &mapping_list;
    while (*slot && *slot != mapping)
        slot = &(*slot)->next;
    if (*slot)
        *slot = mapping->next;
}

static void shared_destroy(vm_shared_mapping_t *mapping)
{
    shared_unlink(mapping);
    for (size_t i = 0; i < mapping->count; i++)
        if (mapping->pages[i])
            file_cache_unpin_page(mapping->pages[i]);
    inode_t *inode = mapping->inode;
    super_block_t *sb = mapping->sb;
    kfree(mapping->pages);
    kfree(mapping);
    /* The final inode release may flush dirty pages. Never recurse into
     * vm_shared_snapshot while holding mapping_lock. */
    mutex_unlock(&mapping_lock);
    inode_put(inode);
    sb_put(sb);
    mutex_lock(&mapping_lock);
}

static void shared_release_range(vm_shared_mapping_t *mapping, uint64_t start, uint64_t end)
{
    for (uint64_t addr = start; addr < end; addr += VM_PAGE_SIZE) {
        size_t index = (addr - mapping->start) / VM_PAGE_SIZE;
        if (index >= mapping->count || !mapping->pages[index])
            continue;
        (void)unmap_page_4k(addr, mapping->cr3);
        file_cache_unpin_page(mapping->pages[index]);
        mapping->pages[index] = NULL;
    }
}

/* The caller must have switched away from cr3 before releasing a task's
 * regions. A shared page is removed from the page table before its cache pin
 * is dropped, so eviction cannot free a still-mapped frame. */
void vm_free_regions(vm_region_t *regions, uint64_t cr3)
{
    mutex_lock(&mapping_lock);
    while (regions) {
        vm_region_t *next = regions->next;
        if (regions->shared) {
            shared_release_range(regions->shared, regions->start, regions->end);
            if (!--regions->shared->refs)
                shared_destroy(regions->shared);
        }
        kfree(regions);
        regions = next;
    }
    mutex_unlock(&mapping_lock);
    (void)cr3;
}

static vm_shared_mapping_t *shared_clone(vm_shared_mapping_t *source, uint64_t child_cr3)
{
    vm_shared_mapping_t *copy = kmalloc(sizeof(*copy));
    if (!copy)
        return NULL;
    *copy = *source;
    copy->next = NULL;
    copy->cr3 = child_cr3;
    copy->refs = 0;
    copy->pages = kmalloc(source->count * sizeof(*copy->pages));
    if (!copy->pages) {
        kfree(copy);
        return NULL;
    }
    memset(copy->pages, 0, source->count * sizeof(*copy->pages));
    inode_get(copy->inode);
    sb_get(copy->sb);
    for (size_t i = 0; i < copy->count; i++) {
        if (source->pages[i]) {
            /* The parent pins each page. The cache lock protects the count. */
            file_cache_retain_page(source->pages[i]);
            copy->pages[i] = source->pages[i];
        }
    }
    copy->next = mapping_list;
    mapping_list = copy;
    return copy;
}

/* Called with mapping_lock by fork; the page-table clone shares MAP_SHARED
 * frames first, and this step registers the child's independent pins. */
vm_region_t *vm_clone_regions(const vm_region_t *source, uint64_t child_cr3)
{
    vm_region_t *head = NULL, **tail = &head;
    for (const vm_region_t *item = source; item; item = item->next) {
        vm_region_t *copy = kmalloc(sizeof(*copy));
        if (!copy)
            goto fail;
        *copy = *item;
        copy->next = NULL;
        if (item->shared) {
            vm_shared_mapping_t *mapping = NULL;
            for (vm_region_t *prior = head; prior; prior = prior->next)
                if (prior->shared && prior->shared->start == item->shared->start &&
                    prior->shared->inode == item->shared->inode &&
                    prior->shared->file_offset == item->shared->file_offset) {
                    mapping = prior->shared;
                    break;
                }
            if (!mapping)
                mapping = shared_clone(item->shared, child_cr3);
            if (!mapping) {
                kfree(copy);
                goto fail;
            }
            copy->shared = mapping;
            mapping->refs++;
        }
        *tail = copy;
        tail = &copy->next;
    }
    return head;
fail:
    while (head) {
        vm_region_t *next = head->next;
        if (head->shared && !--head->shared->refs)
            shared_destroy(head->shared);
        kfree(head);
        head = next;
    }
    return NULL;
}

bool vm_address_shared(const struct pcb *task, uint64_t address)
{
    for (const vm_region_t *area = task->vm_regions; area; area = area->next)
        if (address >= area->start && address < area->end)
            return area->shared != NULL;
    return false;
}

bool vm_address_allowed(const struct pcb *task, uint64_t address, bool writable)
{
    for (const vm_region_t *area = task->vm_regions; area; area = area->next) {
        if (address < area->start)
            break;
        if (address < area->end) {
            if (writable)
                return (area->prot & VM_PROT_WRITE) != 0;
            return (area->prot & (VM_PROT_READ | VM_PROT_WRITE)) != 0;
        }
    }
    return false;
}

static bool vm_gap_free(const vm_region_t *regions, uint64_t start, uint64_t size)
{
    if (start < USER_MMAP_START || start > USER_MMAP_END || size > USER_MMAP_END - start)
        return false;
    uint64_t end = start + size;
    for (const vm_region_t *area = regions; area; area = area->next) {
        if (area->start >= end)
            break;
        if (area->end > start)
            return false;
    }
    return true;
}

static int64_t vm_find_space(const pcb_t *task, uint64_t hint, uint64_t size)
{
    uint64_t start = USER_MMAP_START;
    uint64_t suggested = hint & ~(VM_PAGE_SIZE - 1);
    if (hint && vm_gap_free(task->vm_regions, suggested, size)) {
        start = suggested;
    } else {
        for (vm_region_t *area = task->vm_regions; area; area = area->next) {
            if (area->start >= start && size <= area->start - start)
                break;
            if (area->end > start)
                start = area->end;
        }
        if (start > USER_MMAP_END || size > USER_MMAP_END - start)
            return OS_ERR_NO_MEMORY;
    }
    return (int64_t)start;
}

static void vm_insert_region(pcb_t *task, vm_region_t *area)
{
    vm_region_t **slot = &task->vm_regions;
    while (*slot && (*slot)->start < area->start)
        slot = &(*slot)->next;
    area->next = *slot;
    *slot = area;
}

static bool vm_file_span_valid(const inode_t *inode, uint64_t offset, uint64_t length)
{
    if (offset > inode->size)
        return false;
    uint64_t available = inode->size - offset;
    if (length <= available)
        return true;
    /* The last partial file page may be mapped with a zero-filled tail.
     * Whole pages beyond EOF need SIGBUS, which this snapshot API lacks. */
    return available && (length - 1) / VM_PAGE_SIZE == (available - 1) / VM_PAGE_SIZE;
}

/* File mappings are eager private snapshots. No VFS operation runs from a
 * page-fault handler, including faults raised under a VFS metadata lock. */
static int vm_copy_file(pcb_t *task, file_t *file, uint64_t start, uint64_t length, uint64_t offset,
                        int prot)
{
    inode_t *inode = file->inode;
    uint64_t size = (length + VM_PAGE_SIZE - 1) & ~(VM_PAGE_SIZE - 1);
    uint64_t populated = 0;
    int error = 0;

    read_lock(&inode->i_meta_lock);
    if (!vm_file_span_valid(inode, offset, length)) {
        error = OS_ERR_INVALID;
        goto out;
    }
    uint64_t available = inode->size - offset;
    /* Page tables and other tasks need headroom while the snapshot is built.
     * The physical allocator does not yet recover from total exhaustion. */
    uint64_t pages = size / VM_PAGE_SIZE;
    uint64_t free_pages = mm_free_pages_snapshot();
    if (free_pages < 64 || pages > (free_pages - 64) / 2) {
        error = OS_ERR_NO_MEMORY;
        goto out;
    }
    for (uint64_t index = 0; index < pages; index++) {
        uint64_t phy = alloc_n_pages_4k(1);
        if (!phy) {
            error = OS_ERR_NO_MEMORY;
            break;
        }
        char *page = easy_phy2linear(phy);
        memset(page, 0, VM_PAGE_SIZE);
        uint64_t from = index * VM_PAGE_SIZE;
        uint64_t want = length - from;
        if (want > VM_PAGE_SIZE)
            want = VM_PAGE_SIZE;
        if (from >= available)
            want = 0;
        else if (want > available - from)
            want = available - from;
        file_t snapshot = {.inode = inode, .file_ops = file->file_ops, .pos = offset + from};
        uint64_t copied = 0;
        while (copied < want) {
            bool cached = false;
            ssize_t n = file_cache_read(&snapshot, page + copied, want - copied, &cached);
            if (!cached) {
                int64_t pos = (int64_t)snapshot.pos;
                n = file->file_ops->read(file, page + copied, want - copied, &pos);
                if (n > 0)
                    snapshot.pos = (uint64_t)pos;
            }
            if (n <= 0 || (uint64_t)n > want - copied) {
                error = n < 0 ? (int)n : OS_ERR_IO;
                break;
            }
            copied += (uint64_t)n;
        }
        if (error) {
            free_n_pages_4k(1, phy);
            break;
        }
        put_page_4k(phy, start + from, task->cr3, (prot & VM_PROT_WRITE) ? 1 : 2);
        populated += VM_PAGE_SIZE;
    }
out:
    read_unlock(&inode->i_meta_lock);
    if (error && populated)
        unmap_user_range(start, start + populated, task->cr3);
    return error;
}

static int vm_map_shared(pcb_t *task, file_t *file, vm_region_t *area, uint64_t offset)
{
    inode_t *inode = file->inode;
    size_t count = (area->end - area->start) / VM_PAGE_SIZE;
    uint64_t single_file_limit;
    file_cache_get_limits(NULL, &single_file_limit);
    /* Every page is pinned eagerly. A larger mapping cannot fit the
     * per-inode cache budget, and kmalloc takes a 32-bit byte count. */
    size_t max_cached_pages =
        single_file_limit / VM_PAGE_SIZE + (single_file_limit % VM_PAGE_SIZE != 0);
    if (count > max_cached_pages || count > UINT32_MAX / sizeof(file_page_t *))
        return OS_ERR_NO_MEMORY;
    vm_shared_mapping_t *mapping = kmalloc(sizeof(*mapping));
    if (!mapping)
        return OS_ERR_NO_MEMORY;
    memset(mapping, 0, sizeof(*mapping));
    mapping->pages = kmalloc(count * sizeof(*mapping->pages));
    if (!mapping->pages) {
        kfree(mapping);
        return OS_ERR_NO_MEMORY;
    }
    memset(mapping->pages, 0, count * sizeof(*mapping->pages));
    mapping->inode = inode;
    mapping->sb = file->dentry->in_mnt;
    mapping->cr3 = task->cr3;
    mapping->start = area->start;
    mapping->file_offset = offset;
    mapping->count = count;
    mapping->refs = 1;
    inode_get(inode);
    sb_get(mapping->sb);
    mutex_lock(&inode->i_data_lock);
    read_lock(&inode->i_meta_lock);
    int result = 0;
    if (offset > UINT64_MAX - count * VM_PAGE_SIZE)
        result = OS_ERR_INVALID;
    for (size_t i = 0; !result && i < count; i++) {
        file_page_t *page;
        result = file_cache_pin_page(file, offset / VM_PAGE_SIZE + i, &page);
        if (result < 0) {
            if (result == OS_ERR_AGAIN)
                result = OS_ERR_NO_MEMORY;
            break;
        }
        mapping->pages[i] = page;
        if (offset + i * VM_PAGE_SIZE >= inode->size)
            continue; /* Whole pages beyond EOF fault as SIGBUS. */
        uint64_t phy = (uint64_t)easy_linear2phy(file_cache_page_data(page));
        if (retain_page_4k(phy) < 0) {
            result = OS_ERR_NO_MEMORY;
            break;
        }
        put_page_4k(phy, area->start + i * VM_PAGE_SIZE, task->cr3, 2);
    }
    read_unlock(&inode->i_meta_lock);
    mutex_unlock(&inode->i_data_lock);
    if (result < 0) {
        shared_release_range(mapping, area->start, area->end);
        for (size_t i = 0; i < count; i++)
            if (mapping->pages[i])
                file_cache_unpin_page(mapping->pages[i]);
        inode_put(inode);
        sb_put(mapping->sb);
        kfree(mapping->pages);
        kfree(mapping);
        return result;
    }
    area->shared = mapping;
    mutex_lock(&mapping_lock);
    mapping->next = mapping_list;
    mapping_list = mapping;
    mutex_unlock(&mapping_lock);
    return 0;
}

int vm_shared_snapshot_batch(file_page_t **pages, void **snapshots, size_t pages_count)
{
    mutex_lock(&mapping_lock);
    size_t capacity = 0, count = 0;
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next)
        for (size_t i = 0; i < m->count; i++)
            for (size_t j = 0; j < pages_count; j++)
                if (m->pages[i] == pages[j])
                    capacity++;
    tlb_invalidation_t *entries = capacity ? kmalloc(capacity * sizeof(*entries)) : NULL;
    if (capacity && !entries) {
        mutex_unlock(&mapping_lock);
        return OS_ERR_NO_MEMORY;
    }
    for (size_t j = 0; j < pages_count; j++)
        file_cache_page_freeze(pages[j]);
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next) {
        for (size_t i = 0; i < m->count; i++) {
            bool selected = false;
            for (size_t j = 0; j < pages_count; j++)
                if (m->pages[i] == pages[j])
                    selected = true;
            if (!selected)
                continue;
            uint64_t address = m->start + i * VM_PAGE_SIZE;
            uint64_t *pte = user_page_pte(m->cr3, address);
            if (!pte)
                continue;
            __atomic_fetch_and(pte, ~PAGE_WRITABLE, __ATOMIC_RELEASE);
            entries[count++] = (tlb_invalidation_t){m->cr3, address};
        }
    }
    if (count)
        tlb_transaction_begin(entries, count);
    for (size_t j = 0; j < pages_count; j++) {
        file_cache_page_wait_writers(pages[j]);
        memcpy(snapshots[j], file_cache_page_data(pages[j]), VM_PAGE_SIZE);
    }
    for (size_t j = 0; j < pages_count; j++)
        file_cache_page_thaw(pages[j]);
    if (count)
        tlb_transaction_end();
    if (entries)
        kfree(entries);
    mutex_unlock(&mapping_lock);
    return 0;
}

/* i_data_lock and i_meta_lock are held by the caller. The first transaction
 * stops writable TLB aliases; the second removes stale readable aliases of
 * whole pages that move beyond EOF. A failed setattr leaves mappings intact. */
int vm_shared_set_size(inode_t *inode, struct iattr *attr)
{
    mutex_lock(&mapping_lock);
    size_t capacity = 0, count = 0;
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next)
        if (m->inode == inode)
            capacity += m->count;
    tlb_invalidation_t *entries = capacity ? kmalloc(capacity * sizeof(*entries)) : NULL;
    uint64_t *retired_phys = capacity ? kmalloc(capacity * sizeof(*retired_phys)) : NULL;
    if (capacity && (!entries || !retired_phys)) {
        if (entries)
            kfree(entries);
        if (retired_phys)
            kfree(retired_phys);
        mutex_unlock(&mapping_lock);
        return OS_ERR_NO_MEMORY;
    }
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next) {
        if (m->inode != inode)
            continue;
        for (size_t i = 0; i < m->count; i++) {
            if (!m->pages[i])
                continue;
            file_cache_page_freeze(m->pages[i]);
            uint64_t address = m->start + i * VM_PAGE_SIZE;
            uint64_t *pte = user_page_pte(m->cr3, address);
            if (!pte)
                continue;
            __atomic_fetch_and(pte, ~PAGE_WRITABLE, __ATOMIC_RELEASE);
            entries[count++] = (tlb_invalidation_t){m->cr3, address};
        }
    }
    if (count)
        tlb_transaction_begin(entries, count);
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next)
        if (m->inode == inode)
            for (size_t i = 0; i < m->count; i++)
                if (m->pages[i])
                    file_cache_page_wait_writers(m->pages[i]);
    uint64_t old_size = inode->size;
    int result = inode->inode_ops->setattr(inode, attr);
    if (result == 0) {
        file_cache_resize(inode, old_size, attr->ia_size);
        size_t retired = 0;
        for (vm_shared_mapping_t *m = mapping_list; m; m = m->next) {
            if (m->inode != inode)
                continue;
            for (size_t i = 0; i < m->count; i++) {
                if (!m->pages[i] || m->file_offset + i * VM_PAGE_SIZE < (uint64_t)attr->ia_size)
                    continue;
                uint64_t *pte = user_page_pte(m->cr3, m->start + i * VM_PAGE_SIZE);
                if (pte) {
                    uint64_t old = __atomic_exchange_n(pte, 0, __ATOMIC_ACQ_REL);
                    retired_phys[retired++] = old & 0xfffffffffffff000ULL;
                }
            }
        }
        if (retired && count) {
            tlb_transaction_end();
            tlb_transaction_begin(entries, count);
            /* Old read-only TLB aliases have now disappeared. The physical
             * mapping references can finally be released. */
            for (size_t i = 0; i < retired; i++)
                free_n_pages_4k(1, retired_phys[i]);
        }
    }
    for (vm_shared_mapping_t *m = mapping_list; m; m = m->next)
        if (m->inode == inode)
            for (size_t i = 0; i < m->count; i++)
                if (m->pages[i])
                    file_cache_page_thaw(m->pages[i]);
    if (count)
        tlb_transaction_end();
    if (entries)
        kfree(entries);
    if (retired_phys)
        kfree(retired_phys);
    mutex_unlock(&mapping_lock);
    return result;
}

static vm_region_t *shared_region(pcb_t *task, uint64_t address)
{
    for (vm_region_t *area = task->vm_regions; area; area = area->next)
        if (address >= area->start && address < area->end)
            return area->shared ? area : NULL;
    return NULL;
}

static int shared_copy_begin(pcb_t *task, uint64_t address, file_page_t **page, bool wait)
{
    for (;;) {
        /* A truncate holds mapping_lock while it changes inode->size. Take
         * the write credential under that same lock, so the EOF check and
         * permission to copy cannot straddle a completed truncate. */
        if (wait)
            mutex_lock(&mapping_lock);
        else if (!mutex_trylock(&mapping_lock))
            return OS_ERR_AGAIN;
        vm_region_t *area = shared_region(task, address);
        if (!area) {
            mutex_unlock(&mapping_lock);
            return 0;
        }
        vm_shared_mapping_t *m = area->shared;
        size_t i = (address - m->start) / VM_PAGE_SIZE;
        if (i >= m->count || !m->pages[i]) {
            mutex_unlock(&mapping_lock);
            return OS_ERR_BAD_ADDRESS;
        }
        *page = m->pages[i];
        if (m->file_offset + i * VM_PAGE_SIZE >= shared_size(m)) {
            mutex_unlock(&mapping_lock);
            return OS_ERR_BAD_ADDRESS;
        }
        int result = file_cache_page_write_begin(*page);
        mutex_unlock(&mapping_lock);
        if (result == 0)
            return 1;
        if (!wait)
            return result;
        file_cache_page_wait_thaw(*page);
    }
}

int vm_shared_copy_begin(pcb_t *task, uint64_t address, file_page_t **page)
{
    return shared_copy_begin(task, address, page, true);
}

int vm_shared_copy_begin_nofault(pcb_t *task, uint64_t address, file_page_t **page)
{
    return shared_copy_begin(task, address, page, false);
}

int vm_shared_fault(pcb_t *task, uint64_t address, uint64_t error)
{
    vm_region_t *area = shared_region(task, address);
    if (!area)
        return -1;
    vm_shared_mapping_t *m = area->shared;
    uint64_t aligned = address & ~(VM_PAGE_SIZE - 1);
    size_t i = (aligned - m->start) / VM_PAGE_SIZE;
    if (i >= m->count || !m->pages[i])
        return -1;
    if (m->file_offset + i * VM_PAGE_SIZE >= shared_size(m))
        return -2;
    if (!(error & PAGEFAULT_PRESENT)) {
        /* A truncation must not pass this PTE before a stale EOF check maps
         * it. Keep IRQs enabled while the mutex can sleep so shootdown IPIs
         * still reach this CPU. */
        uint8_t prior = io_sti();
        mutex_lock(&mapping_lock);
        if (m->file_offset + i * VM_PAGE_SIZE >= shared_size(m)) {
            mutex_unlock(&mapping_lock);
            io_set_intr(prior);
            return -2;
        }
        uint64_t phy = (uint64_t)easy_linear2phy(file_cache_page_data(m->pages[i]));
        if (retain_page_4k(phy) < 0) {
            mutex_unlock(&mapping_lock);
            io_set_intr(prior);
            return -1;
        }
        put_page_4k(phy, aligned, task->cr3, 2);
        mutex_unlock(&mapping_lock);
        io_set_intr(prior);
        return 0;
    }
    if (!(error & PAGEFAULT_WRITE) || !(area->prot & VM_PROT_WRITE))
        return -1;
    for (;;) {
        /* The EOF check and PTE.W update must be serialized with truncate.
         * Otherwise truncate can revoke the page between them and a late
         * fault can make the retired mapping writable again. */
        uint8_t prior = io_sti();
        mutex_lock(&mapping_lock);
        if (m->file_offset + i * VM_PAGE_SIZE >= shared_size(m)) {
            mutex_unlock(&mapping_lock);
            io_set_intr(prior);
            return -2;
        }
        uint64_t *pte = user_page_pte(task->cr3, aligned);
        if (!pte) {
            mutex_unlock(&mapping_lock);
            io_set_intr(prior);
            return -1;
        }
        int result = file_cache_page_fault_write(m->pages[i], pte);
        mutex_unlock(&mapping_lock);
        if (result == 0) {
            __asm__ __volatile__("invlpg (%0)" : : "r"(aligned) : "memory");
            io_set_intr(prior);
            return 0;
        }
        file_cache_page_wait_thaw(m->pages[i]);
        io_set_intr(prior);
    }
}

int64_t sys_mmap(uint64_t hint, uint64_t length, int prot, int flags, int fd, uint64_t offset)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread || !length)
        return OS_ERR_INVALID;
    if (flags != (VM_MAP_PRIVATE | VM_MAP_ANON) && flags != VM_MAP_PRIVATE &&
        flags != VM_MAP_SHARED)
        return OS_ERR_UNSUPPORTED;
    if (prot & ~(VM_PROT_READ | VM_PROT_WRITE))
        return OS_ERR_UNSUPPORTED;
    if (length > USER_MMAP_END - USER_MMAP_START)
        return OS_ERR_NO_MEMORY;
    bool anonymous = (flags & VM_MAP_ANON) != 0;
    file_t *file = NULL;
    if (anonymous) {
        if (fd != -1 || offset)
            return OS_ERR_INVALID;
    } else {
        if (offset & (VM_PAGE_SIZE - 1))
            return OS_ERR_INVALID;
        if (fd < 0 || fd >= NR_OPEN_DEFAULT || !(file = task->fds[fd].file))
            return OS_ERR_BAD_FD;
        if (!file->inode || !S_ISREG(file->inode->mode) || !file->file_ops || !file->file_ops->read)
            return OS_ERR_UNSUPPORTED;
        if ((file->flags & O_ACCMODE) == O_WRONLY)
            return OS_ERR_BAD_FD;
        if (flags == VM_MAP_SHARED && (prot & VM_PROT_WRITE) && (file->flags & O_ACCMODE) != O_RDWR)
            return OS_ERR_BAD_FD;
    }
    uint64_t size = (length + VM_PAGE_SIZE - 1) & ~(VM_PAGE_SIZE - 1);
    int64_t start = vm_find_space(task, hint, size);
    if (start < 0)
        return start;
    vm_region_t *area = kmalloc(sizeof(*area));
    if (!area)
        return OS_ERR_NO_MEMORY;
    area->start = (uint64_t)start;
    area->end = (uint64_t)start + size;
    area->prot = (unsigned)prot;
    area->shared = NULL;
    area->next = NULL;
    if (file && prot) {
        int error = flags == VM_MAP_SHARED
                        ? vm_map_shared(task, file, area, offset)
                        : vm_copy_file(task, file, (uint64_t)start, length, offset, prot);
        if (error < 0) {
            kfree(area);
            return error;
        }
    } else if (file) {
        /* PROT_NONE only reserves an inaccessible range. */
        read_lock(&file->inode->i_meta_lock);
        bool valid = vm_file_span_valid(file->inode, offset, length);
        read_unlock(&file->inode->i_meta_lock);
        if (!valid) {
            kfree(area);
            return OS_ERR_INVALID;
        }
    }
    vm_insert_region(task, area);
    return start;
}

int sys_munmap(uint64_t address, uint64_t length)
{
    pcb_t *task = get_current();
    if (task->is_kernel_thread || (address & (VM_PAGE_SIZE - 1)) || !length ||
        address < USER_MMAP_START || address >= USER_MMAP_END || length > USER_MMAP_END - address)
        return OS_ERR_INVALID;
    uint64_t end = address + ((length + VM_PAGE_SIZE - 1) & ~(VM_PAGE_SIZE - 1));
    if (end > USER_MMAP_END)
        return OS_ERR_INVALID;

    /* One contiguous unmap can split at most one region. Reserve its node
     * before changing mappings, so allocation failure is all-or-nothing. */
    vm_region_t *split = NULL;
    for (vm_region_t *area = task->vm_regions; area; area = area->next) {
        if (area->start < address && area->end > end) {
            split = kmalloc(sizeof(*split));
            if (!split)
                return OS_ERR_NO_MEMORY;
            break;
        }
    }
    vm_region_t **slot = &task->vm_regions;
    mutex_lock(&mapping_lock);
    while (*slot) {
        vm_region_t *area = *slot;
        if (area->end <= address) {
            slot = &area->next;
            continue;
        }
        if (area->start >= end)
            break;
        uint64_t from = area->start > address ? area->start : address;
        uint64_t to = area->end < end ? area->end : end;
        if (area->shared)
            shared_release_range(area->shared, from, to);
        else
            unmap_user_range(from, to, task->cr3);
        if (from > area->start && to < area->end) {
            *split = *area;
            if (split->shared)
                split->shared->refs++;
            split->start = to;
            area->end = from;
            area->next = split;
            split = NULL;
            break;
        }
        if (from == area->start && to == area->end) {
            *slot = area->next;
            if (area->shared && !--area->shared->refs)
                shared_destroy(area->shared);
            kfree(area);
            continue;
        }
        if (from == area->start) {
            area->start = to;
            break;
        }
        area->end = from;
        slot = &area->next;
    }
    mutex_unlock(&mapping_lock);
    if (split)
        kfree(split);
    return 0;
}
