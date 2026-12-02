#include "const.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "fs/file_cache.h"
#include "task.h"
#include "lib/string.h"
#include "uconst.h"
#include "uerror.h"

#define VM_PAGE_SIZE 4096ULL

void vm_free_regions(vm_region_t *regions)
{
    while (regions) {
        vm_region_t *next = regions->next;
        kfree(regions);
        regions = next;
    }
}

vm_region_t *vm_clone_regions(const vm_region_t *source)
{
    vm_region_t *head = NULL;
    vm_region_t **tail = &head;
    while (source) {
        vm_region_t *copy = kmalloc(sizeof(*copy));
        if (!copy) {
            vm_free_regions(head);
            return NULL;
        }
        *copy = *source;
        copy->next = NULL;
        *tail = copy;
        tail = &copy->next;
        source = source->next;
    }
    return head;
}

bool vm_address_allowed(const struct pcb *task, uint64_t address,
                        bool writable)
{
    for (const vm_region_t *area = task->vm_regions; area; area = area->next) {
        if (address < area->start) break;
        if (address < area->end) {
            if (writable) return (area->prot & VM_PROT_WRITE) != 0;
            return (area->prot & (VM_PROT_READ | VM_PROT_WRITE)) != 0;
        }
    }
    return false;
}

static bool vm_gap_free(const vm_region_t *regions, uint64_t start,
                        uint64_t size)
{
    if (start < USER_MMAP_START || start > USER_MMAP_END ||
        size > USER_MMAP_END - start)
        return false;
    uint64_t end = start + size;
    for (const vm_region_t *area = regions; area; area = area->next) {
        if (area->start >= end) break;
        if (area->end > start) return false;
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
            if (area->end > start) start = area->end;
        }
        if (start > USER_MMAP_END || size > USER_MMAP_END - start)
            return OS_ERR_NO_MEMORY;
    }
    return (int64_t)start;
}

static void vm_insert_region(pcb_t *task, vm_region_t *area)
{
    vm_region_t **slot = &task->vm_regions;
    while (*slot && (*slot)->start < area->start) slot = &(*slot)->next;
    area->next = *slot;
    *slot = area;
}

static bool vm_file_span_valid(const inode_t *inode, uint64_t offset,
                               uint64_t length)
{
    if (offset > inode->size) return false;
    uint64_t available = inode->size - offset;
    if (length <= available) return true;
    /* The last partial file page may be mapped with a zero-filled tail.
     * Whole pages beyond EOF need SIGBUS, which this snapshot API lacks. */
    return available && (length - 1) / VM_PAGE_SIZE ==
                        (available - 1) / VM_PAGE_SIZE;
}

/* File mappings are eager private snapshots. No VFS operation runs from a
 * page-fault handler, including faults raised under a VFS metadata lock. */
static int vm_copy_file(pcb_t *task, file_t *file, uint64_t start,
                        uint64_t length, uint64_t offset, int prot)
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
        if (!phy) { error = OS_ERR_NO_MEMORY; break; }
        char *page = easy_phy2linear(phy);
        memset(page, 0, VM_PAGE_SIZE);
        uint64_t from = index * VM_PAGE_SIZE;
        uint64_t want = length - from;
        if (want > VM_PAGE_SIZE) want = VM_PAGE_SIZE;
        if (from >= available) want = 0;
        else if (want > available - from) want = available - from;
        file_t snapshot = {.inode = inode, .file_ops = file->file_ops,
                           .pos = offset + from};
        uint64_t copied = 0;
        while (copied < want) {
            bool cached = false;
            ssize_t n = file_cache_read(&snapshot, page + copied,
                                        want - copied, &cached);
            if (!cached) {
                int64_t pos = (int64_t)snapshot.pos;
                n = file->file_ops->read(file, page + copied,
                                          want - copied, &pos);
                if (n > 0) snapshot.pos = (uint64_t)pos;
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
        put_page_4k(phy, start + from, task->cr3,
                    (prot & VM_PROT_WRITE) ? 1 : 2);
        populated += VM_PAGE_SIZE;
    }
out:
    read_unlock(&inode->i_meta_lock);
    if (error && populated)
        unmap_user_range(start, start + populated, task->cr3);
    return error;
}

int64_t sys_mmap(uint64_t hint, uint64_t length, int prot, int flags,
                 int fd, uint64_t offset)
{
    pcb_t *task = get_current();
    if (task->is_ker || !length)
        return OS_ERR_INVALID;
    if (flags != (VM_MAP_PRIVATE | VM_MAP_ANON) && flags != VM_MAP_PRIVATE)
        return OS_ERR_UNSUPPORTED;
    if (prot & ~(VM_PROT_READ | VM_PROT_WRITE))
        return OS_ERR_UNSUPPORTED;
    if (length > USER_MMAP_END - USER_MMAP_START)
        return OS_ERR_NO_MEMORY;
    bool anonymous = (flags & VM_MAP_ANON) != 0;
    file_t *file = NULL;
    if (anonymous) {
        if (fd != -1 || offset) return OS_ERR_INVALID;
    } else {
        if (offset & (VM_PAGE_SIZE - 1)) return OS_ERR_INVALID;
        if (fd < 0 || fd >= NR_OPEN_DEFAULT || !(file = task->fds[fd].file))
            return OS_ERR_BAD_FD;
        if (!file->inode || !S_ISREG(file->inode->mode) ||
            !file->file_ops || !file->file_ops->read)
            return OS_ERR_UNSUPPORTED;
        if ((file->flags & O_ACCMODE) == O_WRONLY)
            return OS_ERR_BAD_FD;
    }
    uint64_t size = (length + VM_PAGE_SIZE - 1) & ~(VM_PAGE_SIZE - 1);
    int64_t start = vm_find_space(task, hint, size);
    if (start < 0) return start;
    vm_region_t *area = kmalloc(sizeof(*area));
    if (!area) return OS_ERR_NO_MEMORY;
    area->start = (uint64_t)start;
    area->end = (uint64_t)start + size;
    area->prot = (unsigned)prot;
    area->next = NULL;
    if (file && prot) {
        int error = vm_copy_file(task, file, (uint64_t)start,
                                 length, offset, prot);
        if (error < 0) {
            kfree(area);
            return error;
        }
    } else if (file) {
        /* PROT_NONE only reserves an inaccessible range. */
        read_lock(&file->inode->i_meta_lock);
        bool valid = vm_file_span_valid(file->inode, offset, length);
        read_unlock(&file->inode->i_meta_lock);
        if (!valid) { kfree(area); return OS_ERR_INVALID; }
    }
    vm_insert_region(task, area);
    return start;
}

int sys_munmap(uint64_t address, uint64_t length)
{
    pcb_t *task = get_current();
    if (task->is_ker || (address & (VM_PAGE_SIZE - 1)) || !length ||
        address < USER_MMAP_START || address >= USER_MMAP_END ||
        length > USER_MMAP_END - address)
        return OS_ERR_INVALID;
    uint64_t end = address + ((length + VM_PAGE_SIZE - 1) &
                              ~(VM_PAGE_SIZE - 1));
    if (end > USER_MMAP_END) return OS_ERR_INVALID;

    /* One contiguous unmap can split at most one region. Reserve its node
     * before changing mappings, so allocation failure is all-or-nothing. */
    vm_region_t *split = NULL;
    for (vm_region_t *area = task->vm_regions; area; area = area->next) {
        if (area->start < address && area->end > end) {
            split = kmalloc(sizeof(*split));
            if (!split) return OS_ERR_NO_MEMORY;
            break;
        }
    }
    vm_region_t **slot = &task->vm_regions;
    while (*slot) {
        vm_region_t *area = *slot;
        if (area->end <= address) { slot = &area->next; continue; }
        if (area->start >= end) break;
        uint64_t from = area->start > address ? area->start : address;
        uint64_t to = area->end < end ? area->end : end;
        unmap_user_range(from, to, task->cr3);
        if (from > area->start && to < area->end) {
            *split = *area;
            split->start = to;
            area->end = from;
            area->next = split;
            split = NULL;
            break;
        }
        if (from == area->start && to == area->end) {
            *slot = area->next;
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
    if (split) kfree(split);
    return 0;
}
