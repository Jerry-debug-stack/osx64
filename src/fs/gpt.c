#include "mm/mm.h"
#include "fs/block.h"
#include "fs/devfs.h"
#include "fs/fs.h"
#include "lib/string.h"
#include "view/view.h"
#include "const.h"
#include <stddef.h>

extern vfs_manager_t vfs_mgr;

/* GPT is little endian on disk. The prefix is all we need from each entry;
 * the CRC still covers the complete entry array, including unused entries. */
typedef struct {
    uint8_t signature[8];
    uint32_t revision, size, crc, reserved;
    uint64_t current_lba, alternate_lba, first_usable, last_usable;
    uint8_t disk_guid[16];
    uint64_t entries_lba;
    uint32_t entry_count, entry_size, entries_crc;
} __attribute__((packed)) gpt_header_t;

typedef struct {
    uint8_t type_guid[16], unique_guid[16];
    uint64_t first_lba, last_lba, attributes;
} __attribute__((packed)) gpt_entry_prefix_t;

_Static_assert(sizeof(gpt_header_t) == 92, "GPT header prefix layout");
_Static_assert(offsetof(gpt_header_t, entries_lba) == 72, "GPT entry-array offset");
_Static_assert(sizeof(gpt_entry_prefix_t) == 56, "GPT entry prefix layout");

typedef struct {
    uint64_t first_lba, last_lba, attributes;
    uint32_t index;
    uint8_t type_guid[16], unique_guid[16];
} gpt_part_desc_t;

#define GPT_MAX_ENTRIES 1024U
#define GPT_MAX_ARRAY_BYTES (1024U * 1024U)

static uint32_t gpt_crc_continue(uint32_t crc, const uint8_t *data, size_t size)
{
    while (size--) {
        crc ^= *data++;
        for (int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return crc;
}

static bool gpt_guid_empty(const uint8_t *guid)
{
    for (int i = 0; i < 16; i++)
        if (guid[i])
            return false;
    return true;
}

static int gpt_read_header(block_device_t *disk, uint64_t lba, gpt_header_t *header,
                           uint8_t *sector)
{
    if (partition_read(disk, lba, 1, sector) != 0)
        return OS_ERR_IO;
    memcpy(header, sector, sizeof(*header));
    uint32_t expected = header->crc;
    ((gpt_header_t *)sector)->crc = 0;
    if (memcmp(header->signature, "EFI PART", 8) != 0 || header->revision != 0x00010000 ||
        header->size < sizeof(*header) || header->size > disk->block_size || header->reserved ||
        ~gpt_crc_continue(~0U, sector, header->size) != expected || header->current_lba != lba ||
        header->alternate_lba != (lba == 1 ? disk->total_blocks - 1 : 1) ||
        header->first_usable > header->last_usable ||
        header->last_usable >= disk->total_blocks - 1 || header->entry_count == 0 ||
        header->entry_count > GPT_MAX_ENTRIES || header->entry_size < 128 ||
        header->entry_size > 4096 || (header->entry_size & (header->entry_size - 1)) != 0)
        return OS_ERR_BAD_FORMAT;

    uint64_t bytes = (uint64_t)header->entry_count * header->entry_size;
    uint64_t sectors = (bytes + disk->block_size - 1) / disk->block_size;
    if (bytes < 16384 || bytes > GPT_MAX_ARRAY_BYTES || header->first_usable < 2 + sectors ||
        header->last_usable >= disk->total_blocks - 1 - sectors ||
        header->entries_lba >= disk->total_blocks ||
        sectors > disk->total_blocks - header->entries_lba ||
        (lba == 1 &&
         (header->entries_lba <= 1 || header->entries_lba + sectors > header->first_usable)) ||
        (lba != 1 &&
         (header->entries_lba <= header->last_usable || header->entries_lba + sectors > lba)))
        return OS_ERR_BAD_FORMAT;
    return 0;
}

static int gpt_read_entries(block_device_t *disk, const gpt_header_t *header, uint8_t *sector,
                            gpt_part_desc_t *parts, uint32_t *used)
{
    uint64_t bytes = (uint64_t)header->entry_count * header->entry_size;
    uint32_t crc = ~0U, count = 0;
    gpt_entry_prefix_t prefix;
    memset(&prefix, 0, sizeof(prefix));
    for (uint64_t offset = 0; offset < bytes;) {
        uint64_t lba = header->entries_lba + offset / disk->block_size;
        if (partition_read(disk, lba, 1, sector) != 0)
            return OS_ERR_IO;
        size_t length = disk->block_size;
        if (length > bytes - offset)
            length = (size_t)(bytes - offset);
        crc = gpt_crc_continue(crc, sector, length);
        for (size_t i = 0; i < length; i++) {
            uint64_t at = offset + i;
            uint32_t entry_pos = at % header->entry_size;
            if (entry_pos < sizeof(prefix))
                ((uint8_t *)&prefix)[entry_pos] = sector[i];
            if (entry_pos + 1 != header->entry_size)
                continue;
            if (gpt_guid_empty(prefix.type_guid))
                continue;
            if (gpt_guid_empty(prefix.unique_guid) || prefix.first_lba < header->first_usable ||
                prefix.last_lba > header->last_usable || prefix.first_lba > prefix.last_lba)
                return OS_ERR_BAD_FORMAT;
            for (uint32_t j = 0; j < count; j++)
                if ((prefix.first_lba <= parts[j].last_lba &&
                     parts[j].first_lba <= prefix.last_lba) ||
                    memcmp(prefix.unique_guid, parts[j].unique_guid, 16) == 0)
                    return OS_ERR_BAD_FORMAT;
            gpt_part_desc_t *part = &parts[count++];
            part->first_lba = prefix.first_lba;
            part->last_lba = prefix.last_lba;
            part->attributes = prefix.attributes;
            part->index = at / header->entry_size + 1;
            memcpy(part->type_guid, prefix.type_guid, 16);
            memcpy(part->unique_guid, prefix.unique_guid, 16);
        }
        offset += length;
    }
    if (~crc != header->entries_crc)
        return OS_ERR_BAD_FORMAT;
    *used = count;
    return 0;
}

static int gpt_register_partition(block_device_t *disk, const gpt_part_desc_t *desc)
{
    static const uint8_t linux_guid[16] = {0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,
                                           0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4};
    static const uint8_t efi_system_guid[16] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                                0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};
    partition_t *part = kmalloc(sizeof(*part));
    if (!part)
        return OS_ERR_NO_MEMORY;
    memset(part, 0, sizeof(*part));
    part->parent = disk;
    part->start_lba = desc->first_lba;
    part->sector_count = desc->last_lba - desc->first_lba + 1;
    part->gpt = 1;
    part->bootable = (desc->attributes & 4) ? 0x80 : 0;
    part->part_type = memcmp(desc->type_guid, linux_guid, 16) == 0        ? PARTITION_LINUX
                      : memcmp(desc->type_guid, efi_system_guid, 16) == 0 ? PARTITION_EFI_SYSTEM
                                                                          : 0;
    memcpy(part->type_guid, desc->type_guid, 16);
    memcpy(part->unique_guid, desc->unique_guid, 16);
    part->device.type = BLOCK_PARTITION;
    part->device.block_size = disk->block_size;
    part->device.total_blocks = part->sector_count;
    part->device.read = partition_read;
    part->device.write = partition_write;
    part->device.private_data = part;
    sprintf(part->device.name, "%s%u", (uint32_t)sizeof(part->device.name), disk->name,
            desc->index);
    int ret = block_register(&part->device, true);
    if (ret < 0) {
        kfree(part);
        return ret;
    }
    (void)block_refresh_uuid(part);
    wb_printf("[  GPT  ] loaded %s start=%lu sectors=%lu uuid=%s\n", part->device.name,
              part->start_lba, part->sector_count, part->uuid ? part->uuid : "unknown");
    return 0;
}

int gpt_scan(block_device_t *disk, bool locked)
{
    if (disk->total_blocks < 8)
        return OS_ERR_BAD_FORMAT;
    uint8_t *sector = kmalloc(disk->block_size);
    gpt_part_desc_t *parts = kmalloc(GPT_MAX_ENTRIES * sizeof(*parts));
    if (!sector || !parts) {
        if (sector)
            kfree(sector);
        if (parts)
            kfree(parts);
        return OS_ERR_NO_MEMORY;
    }
    gpt_header_t primary, backup;
    int primary_ret = gpt_read_header(disk, 1, &primary, sector);
    uint32_t primary_count = 0, backup_count = 0;
    if (primary_ret == 0)
        primary_ret = gpt_read_entries(disk, &primary, sector, parts, &primary_count);
    int backup_ret = gpt_read_header(disk, disk->total_blocks - 1, &backup, sector);
    if (backup_ret == 0 && primary_ret == 0 &&
        (memcmp(primary.disk_guid, backup.disk_guid, 16) != 0 ||
         primary.first_usable != backup.first_usable || primary.last_usable != backup.last_usable ||
         primary.entry_count != backup.entry_count || primary.entry_size != backup.entry_size ||
         primary.entries_crc != backup.entries_crc))
        backup_ret = OS_ERR_BAD_FORMAT;
    bool reread_primary = primary_ret == 0 && backup_ret == 0;
    if (backup_ret == 0)
        backup_ret = gpt_read_entries(disk, &backup, sector, parts, &backup_count);
    if (primary_ret == 0 && backup_ret == 0 && backup_count != primary_count)
        backup_ret = OS_ERR_BAD_FORMAT;
    if (reread_primary)
        primary_ret = gpt_read_entries(disk, &primary, sector, parts, &primary_count);
    if (reread_primary && primary_ret != 0 && backup_ret == 0)
        backup_ret = gpt_read_entries(disk, &backup, sector, parts, &backup_count);
    if (primary_ret != 0 && backup_ret != 0) {
        wb_printf("[  GPT  ] both partition tables invalid\n");
        kfree(parts);
        kfree(sector);
        return OS_ERR_BAD_FORMAT;
    }
    if (primary_ret != 0)
        wb_printf("[  GPT  ] primary invalid; using backup read-only\n");
    else if (backup_ret != 0)
        wb_printf("[  GPT  ] backup invalid; using primary read-only\n");
    uint32_t count = primary_ret == 0 ? primary_count : backup_count;
    if (!locked) {
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
    }
    real_device_t *real = (real_device_t *)disk;
    list_head_t *old_tail = real->children.list.prev;
    int ret = 0;
    for (uint32_t i = 0; i < count; i++) {
        ret = gpt_register_partition(disk, &parts[i]);
        if (ret < 0)
            break;
    }
    if (ret < 0) {
        list_head_t *pos = old_tail->next;
        while (pos != &real->children.list) {
            list_head_t *next = pos->next;
            partition_t *part = container_of(pos, partition_t, sibling_link);
            if (__devfs_unregister_locked(part->device.name) != 0 ||
                block_unregister(&part->device) != 0)
                wb_printf("[  GPT  ] failed to roll back %s\n", part->device.name);
            pos = next;
        }
    }
    if (!locked) {
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);
    }
    kfree(parts);
    kfree(sector);
    return ret;
}
