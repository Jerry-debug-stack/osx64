#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "const.h"
#include "mm/mm.h"
#include "mm/mmap.h"
#include "fs/file_cache.h"
#include "mm/page_pool.h"
#include "task.h"
#include "lib/string.h"
#include "uerror.h"

/* 1: mapped and writable as requested, 2: mapped but PTE write-protected,
 * 0: absent, -1: forbidden mapping. VMA permissions are checked separately. */
static int user_page_state(uint64_t page, uint64_t cr3, bool writable)
{
    uint64_t indices[4] = {
        page >> TABLE_LEVEL_1_BITS,
        (page >> TABLE_LEVEL_2_BITS) & 0x1ff,
        (page >> TABLE_LEVEL_3_BITS) & 0x1ff,
        (page >> TABLE_LEVEL_4_BITS) & 0x1ff
    };
    uint64_t *table = (uint64_t *)cr3;
    for (int level = 0; level < 4; level++) {
        uint64_t entry = table[indices[level]];
        if (!(entry & PAGE_PRESENT))
            return 0;
        if (!(entry & PAGE_USER_MODE) ||
            (level < 3 && (entry & PAGE_BIG_ENTRY)))
            return -1;
        if (level == 3)
            return writable && !(entry & PAGE_WRITABLE) ? 2 : 1;
        table = easy_phy2linear(entry & 0xfffffffffffff000ULL);
    }
    return -1;
}

bool user_buffer_accessible(uint64_t cr3, const void *buffer,
                            size_t length, bool writable)
{
    if (!length)
        return true;
    uint64_t start = (uint64_t)buffer;
    if (start >= USER_STACK_TOP || length > USER_STACK_TOP - start)
        return false;

    pcb_t *task = get_current();
    uint64_t last = (start + length - 1) & ~0xfffULL;
    for (uint64_t page = start & ~0xfffULL; ; page += 4096) {
        int state = user_page_state(page, cr3, writable);
        bool lazy = cr3 == task->cr3 &&
                    ((page >= USER_HEAP_START && page < task->user_brk) ||
                     (page >= USER_MMAP_START && page < USER_MMAP_END &&
                      vm_address_allowed(task, page, writable)) ||
                     (page >= USER_STACK_START && page < USER_STACK_TOP));
        bool protected_mapping = state == 2 &&
            page >= USER_MMAP_START && page < USER_MMAP_END &&
            cr3 == task->cr3 && vm_address_allowed(task, page, true);
        if (state < 0 || (state == 0 && !lazy) ||
            (state == 2 && !protected_mapping))
            return false;
        if (page == last)
            return true;
    }
}

int copy_to_user_nofault(void *dest, const void *source, size_t length)
{
    if (!user_buffer_accessible(get_current()->cr3, dest, length, true))
        return OS_ERR_BAD_ADDRESS;
    if (length) {
        uint64_t first = (uint64_t)dest & ~0xfffULL;
        uint64_t last = ((uint64_t)dest + length - 1) & ~0xfffULL;
        for (uint64_t page = first; ; page += 4096) {
            int state = user_page_state(page, get_current()->cr3, true);
            if (state != 1 &&
                !(state == 2 && vm_address_shared(get_current(), page)))
                return OS_ERR_AGAIN;
            if (page == last) break;
        }
    }
    size_t done = 0;
    while (done < length) {
        uint64_t address = (uint64_t)dest + done;
        size_t offset = address & 0xfff;
        size_t take = 4096 - offset;
        if (take > length - done) take = length - done;
        file_page_t *page = NULL;
        int shared = vm_shared_copy_begin_nofault(get_current(), address,
                                                  &page);
        if (shared < 0) return shared;
        if (shared) {
            memcpy((char *)file_cache_page_data(page) + offset,
                   (const char *)source + done, take);
            file_cache_page_write_end(page);
        } else {
            memcpy((char *)dest + done, (const char *)source + done, take);
        }
        done += take;
    }
    return 0;
}

int copy_to_user(void *dest, const void *source, size_t length)
{
    if (!user_buffer_accessible(get_current()->cr3, dest, length, true))
        return OS_ERR_BAD_ADDRESS;
    size_t done = 0;
    while (done < length) {
        uint64_t address = (uint64_t)dest + done;
        size_t offset = address & 0xfff;
        size_t take = 4096 - offset;
        if (take > length - done) take = length - done;
        file_page_t *page = NULL;
        int shared = vm_shared_copy_begin(get_current(), address, &page);
        if (shared < 0) return shared;
        if (shared) {
            memcpy((char *)file_cache_page_data(page) + offset,
                   (const char *)source + done, take);
            file_cache_page_write_end(page);
        } else {
            memcpy((char *)dest + done, (const char *)source + done, take);
        }
        done += take;
    }
    return 0;
}

int put_user(char value, char *buf)
{
    return copy_to_user(buf, &value, 1);
}

bool user_cstring_accessible(uint64_t cr3, const char *string,
                             size_t max_bytes)
{
    if (!string)
        return false;
    uint64_t start = (uint64_t)string;
    for (size_t offset = 0; offset < max_bytes;) {
        if (offset > UINT64_MAX - start)
            return false;
        uint64_t address = start + offset;
        size_t span = 4096 - (address & 0xfff);
        if (span > max_bytes - offset)
            span = max_bytes - offset;
        if (!user_buffer_accessible(cr3, (const void *)address, span, false))
            return false;
        for (size_t i = 0; i < span; i++) {
            if (string[offset + i] == '\0')
                return true;
        }
        offset += span;
    }
    return false;
}
