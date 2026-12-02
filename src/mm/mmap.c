#include "const.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "task.h"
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

int64_t sys_mmap(uint64_t hint, uint64_t length, int prot, int flags,
                 int fd, uint64_t offset)
{
    pcb_t *task = get_current();
    if (task->is_ker || !length || fd != -1 || offset)
        return OS_ERR_INVALID;
    if (flags != (VM_MAP_PRIVATE | VM_MAP_ANON) ||
        (prot & ~(VM_PROT_READ | VM_PROT_WRITE)))
        return OS_ERR_UNSUPPORTED;
    if (length > USER_MMAP_END - USER_MMAP_START)
        return OS_ERR_NO_MEMORY;
    uint64_t size = (length + VM_PAGE_SIZE - 1) & ~(VM_PAGE_SIZE - 1);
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
    vm_region_t *area = kmalloc(sizeof(*area));
    if (!area) return OS_ERR_NO_MEMORY;
    area->start = start;
    area->end = start + size;
    area->prot = (unsigned)prot;
    vm_region_t **slot = &task->vm_regions;
    while (*slot && (*slot)->start < start) slot = &(*slot)->next;
    area->next = *slot;
    *slot = area;
    return (int64_t)start;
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
