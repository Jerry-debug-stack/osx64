#include <stddef.h>
#include <stdint.h>
#include "fs/ext2.h"

bool ext2_dir_entry_valid(const uint8_t *block, uint32_t block_size,
                          uint32_t offset)
{
    const uint32_t header_size = offsetof(ext2_dir_entry_2_t, name);
    if (!block || offset > block_size || block_size - offset < header_size)
        return false;
    const ext2_dir_entry_2_t *entry = (const void *)(block + offset);
    uint32_t length = entry->rec_len;
    if (length < header_size || (length & 3) || length > block_size - offset)
        return false;
    if (entry->name_len > length - header_size)
        return false;
    return true;
}
