/* FAT32 mount. Disk offsets and directory positions are checked before use;
 * metadata writers serialize through io_lock and publish directory size last. */
#include "fs/fat32.h"
#include "fs/fat_case.h"
#include "fs/fat_time.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "lib/timer.h"
#include "lib/string.h"
#include "uerror.h"
#include "uconst.h"
#include "uutf8.h"
#include "const.h"

#define FAT32_EOC 0x0ffffff8U
#define FAT32_BAD 0x0ffffff7U
#define FAT32_RESERVED 0x0ffffff0U
#define FAT32_ATTR_LFN 0x0fU
#define FAT32_ATTR_DIR 0x10U
#define FAT32_ATTR_VOLUME 0x08U
#define FAT32_ATTR_READ_ONLY 0x01U
#define FAT32_LFN_SLOTS 20U

typedef struct {
    /* BPB-derived geometry and FAT selection. */
    uint32_t sector_size;
    uint32_t sectors_per_cluster;
    uint32_t cluster_bytes;
    uint32_t reserved_sectors;
    uint32_t fat_start;
    uint32_t fat_sectors;
    uint32_t data_start;
    uint32_t cluster_count;
    uint32_t root_cluster;
    uint32_t next_free;
    uint16_t fsinfo_sector;
    uint16_t backup_boot_sector;
    uint8_t fat_count;
    uint8_t active_fat;

    /* Backing partition and serialized metadata operations. */
    block_device_t *device;
    mutex_t io_lock; /* Serializes sector read/modify/write across aliases. */
    bool metadata_error;
} fat32_info_t;

static bool fat_has_error(const fat32_info_t *fs)
{
    return __atomic_load_n(&fs->metadata_error, __ATOMIC_ACQUIRE);
}

static void fat_mark_error(fat32_info_t *fs)
{
    __atomic_store_n(&fs->metadata_error, true, __ATOMIC_RELEASE);
}

typedef struct {
    uint32_t first_cluster;
    uint8_t attrs;
    bool unlinked;
    int64_t atime_sec;
    int64_t mtime_sec;
    int64_t ctime_sec;
} fat32_node_t;

typedef struct {
    uint64_t ino;
    uint32_t first_cluster;
    uint32_t size;
    uint8_t attrs;
    uint8_t short_name[11];
    uint8_t raw_entry[32];
    uint8_t lfn_count;
    uint64_t lfn_slots[FAT32_LFN_SLOTS];
    char name[MAX_NAME + 1];
} fat32_entry_t;

typedef struct {
    /* Traversal position and cycle detection. */
    uint32_t cluster;
    uint32_t cycle_probe;
    uint32_t cluster_steps;
    uint32_t sector_in_cluster;
    uint64_t slot;
    uint64_t visible_index;
    uint8_t *sector;
    bool ended;
    bool pending;

    /* Pending short entry and preceding long-name sequence. */
    fat32_entry_t pending_entry;
    uint8_t lfn_checksum;
    uint8_t lfn_expected;
    uint8_t lfn_count;
    uint16_t lfn[FAT32_LFN_SLOTS * 13];
    uint64_t lfn_slots[FAT32_LFN_SLOTS];
} fat32_iter_t;

static uint16_t fat16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t fat32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool fat_cluster_valid(const fat32_info_t *fs, uint32_t cluster)
{
    return cluster >= 2 && cluster - 2 < fs->cluster_count;
}

static int fat_read_sector(const fat32_info_t *fs, uint64_t sector, void *buf)
{
    if (sector >= fs->device->total_blocks)
        return OS_ERR_BAD_FORMAT;
    int result = partition_read(fs->device, sector, 1, buf);
    return result < 0 ? result : 0;
}

static int fat_cluster_sector(const fat32_info_t *fs, uint32_t cluster, uint32_t within,
                              uint64_t *lba);
static void fat_stamp_entry(uint8_t *entry, bool created);

/* EOC is represented as zero only after the on-disk value is validated. */
static int fat_next(const fat32_info_t *fs, uint32_t cluster, uint8_t *scratch, uint32_t *next)
{
    if (!fat_cluster_valid(fs, cluster))
        return OS_ERR_BAD_FORMAT;
    uint64_t at = (uint64_t)cluster * 4;
    if (at + 4 > (uint64_t)fs->fat_sectors * fs->sector_size)
        return OS_ERR_BAD_FORMAT;
    int result = fat_read_sector(fs, fs->fat_start + at / fs->sector_size, scratch);
    if (result < 0)
        return result;
    uint32_t value = fat32(scratch + at % fs->sector_size) & 0x0fffffffU;
    if (value >= FAT32_EOC) {
        *next = 0;
        return 0;
    }
    if (value == 0 || value == 1 || (value >= FAT32_RESERVED && value <= FAT32_BAD) ||
        !fat_cluster_valid(fs, value))
        return OS_ERR_BAD_FORMAT;
    *next = value;
    return 0;
}

/* All metadata mutation helpers below require io_lock. FAT copies are
 * updated inactive-first so the primary read path changes last. */
static int fat_raw_entry(const fat32_info_t *fs, uint32_t cluster, uint8_t *scratch,
                         uint32_t *value)
{
    if (!fat_cluster_valid(fs, cluster))
        return OS_ERR_BAD_FORMAT;
    uint64_t at = (uint64_t)cluster * 4;
    if (at + 4 > (uint64_t)fs->fat_sectors * fs->sector_size)
        return OS_ERR_BAD_FORMAT;
    int result = fat_read_sector(fs, fs->fat_start + at / fs->sector_size, scratch);
    if (result < 0)
        return result;
    *value = fat32(scratch + at % fs->sector_size) & 0x0fffffffU;
    return 0;
}

static int fat_set_entry(fat32_info_t *fs, uint32_t cluster, uint32_t value, uint8_t *scratch)
{
    if (!fat_cluster_valid(fs, cluster) || value > 0x0fffffffU)
        return OS_ERR_BAD_FORMAT;
    uint64_t at = (uint64_t)cluster * 4;
    for (uint32_t order = 0; order < fs->fat_count; order++) {
        uint32_t copy = (fs->active_fat + order + 1) % fs->fat_count;
        uint64_t lba = fs->fat_start - (uint64_t)fs->active_fat * fs->fat_sectors +
                       (uint64_t)copy * fs->fat_sectors + at / fs->sector_size;
        int result = fat_read_sector(fs, lba, scratch);
        if (result < 0) {
            fat_mark_error(fs);
            return result;
        }
        uint32_t old = fat32(scratch + at % fs->sector_size);
        uint32_t updated = (old & 0xf0000000U) | value;
        uint8_t *entry = scratch + at % fs->sector_size;
        entry[0] = updated;
        entry[1] = updated >> 8;
        entry[2] = updated >> 16;
        entry[3] = updated >> 24;
        result = partition_write_fs(fs->device, lba, 1, scratch);
        if (result < 0) {
            fat_mark_error(fs);
            return result;
        }
    }
    return 0;
}

static int fat_fsinfo_change(fat32_info_t *fs, int delta, uint8_t *scratch)
{
    if (fs->fsinfo_sector == 0xffff || !fs->fsinfo_sector ||
        fs->fsinfo_sector >= fs->reserved_sectors)
        return 0;
    uint32_t backup = (uint32_t)fs->backup_boot_sector + fs->fsinfo_sector;
    uint32_t locations[2] = {
        fs->fsinfo_sector,
        fs->backup_boot_sector != 0xffff && backup < fs->reserved_sectors ? backup : UINT32_MAX};
    for (unsigned i = 0; i < 2; i++) {
        if (locations[i] == UINT32_MAX)
            continue;
        int result = fat_read_sector(fs, locations[i], scratch);
        if (result < 0) {
            fat_mark_error(fs);
            return result;
        }
        if (fat32(scratch) != 0x41615252 || fat32(scratch + 484) != 0x61417272 ||
            fat32(scratch + 508) != 0xaa550000)
            continue;
        uint32_t free_count = fat32(scratch + 488);
        if (free_count <= fs->cluster_count &&
            (delta > 0 ? free_count < fs->cluster_count : free_count > 0))
            free_count += delta;
        else
            free_count = UINT32_MAX; /* Unknown is valid FAT32 FSInfo. */
        for (unsigned byte = 0; byte < 4; byte++) {
            scratch[488 + byte] = free_count >> (byte * 8);
            scratch[492 + byte] = fs->next_free >> (byte * 8);
        }
        result = partition_write_fs(fs->device, locations[i], 1, scratch);
        if (result < 0) {
            fat_mark_error(fs);
            return result;
        }
    }
    return 0;
}

static int fat_allocate_cluster(fat32_info_t *fs, uint8_t *scratch, uint32_t *out)
{
    if (fat_has_error(fs))
        return OS_ERR_IO;
    int result;
    uint32_t hint = fs->next_free;
    if (!fat_cluster_valid(fs, hint))
        hint = 2;
    for (uint32_t tried = 0; tried < fs->cluster_count; tried++) {
        uint32_t cluster = 2 + (hint - 2 + tried) % fs->cluster_count;
        uint32_t value;
        result = fat_raw_entry(fs, cluster, scratch, &value);
        if (result < 0)
            return result;
        if (value)
            continue;
        uint64_t lba;
        result = fat_cluster_sector(fs, cluster, 0, &lba);
        if (result < 0)
            return result;
        memset(scratch, 0, fs->sector_size);
        for (uint32_t i = 0; i < fs->sectors_per_cluster; i++) {
            result = partition_write_fs(fs->device, lba + i, 1, scratch);
            if (result < 0)
                return result;
        }
        result = fat_set_entry(fs, cluster, FAT32_EOC, scratch);
        if (result < 0)
            return result;
        fs->next_free = cluster + 1;
        if (!fat_cluster_valid(fs, fs->next_free))
            fs->next_free = 2;
        result = fat_fsinfo_change(fs, -1, scratch);
        if (result < 0)
            return result;
        *out = cluster;
        return 0;
    }
    return OS_ERR_NO_SPACE;
}

typedef struct {
    uint32_t cluster;
    uint32_t cycle_probe;
    uint32_t index;
    bool extended;
} fat_chain_cursor_t;

static int fat_chain_start(fat32_info_t *fs, fat32_node_t *node, uint8_t *scratch,
                           fat_chain_cursor_t *cursor)
{
    memset(cursor, 0, sizeof(*cursor));
    if (node->first_cluster) {
        if (!fat_cluster_valid(fs, node->first_cluster))
            return OS_ERR_BAD_FORMAT;
        cursor->cluster = cursor->cycle_probe = node->first_cluster;
        return 0;
    }
    int result = fat_allocate_cluster(fs, scratch, &cursor->cluster);
    if (result < 0)
        return result;
    node->first_cluster = cursor->cluster;
    cursor->extended = true;
    return 0;
}

static int fat_chain_advance(fat32_info_t *fs, fat_chain_cursor_t *cursor, uint32_t old_clusters,
                             uint8_t *scratch)
{
    if (cursor->index + 1 >= fs->cluster_count)
        return OS_ERR_NO_SPACE;
    uint32_t next;
    int result = fat_next(fs, cursor->cluster, scratch, &next);
    if (result < 0)
        return result;
    if (!next) {
        if (cursor->index + 1 < old_clusters)
            return OS_ERR_BAD_FORMAT;
        result = fat_allocate_cluster(fs, scratch, &next);
        if (result < 0)
            return result;
        result = fat_set_entry(fs, cursor->cluster, next, scratch);
        if (result < 0)
            return result;
        cursor->extended = true;
        cursor->cycle_probe = 0;
    } else if (!cursor->extended) {
        for (unsigned i = 0; i < 2 && cursor->cycle_probe; i++) {
            result = fat_next(fs, cursor->cycle_probe, scratch, &cursor->cycle_probe);
            if (result < 0)
                return result;
        }
        if (cursor->cycle_probe && cursor->cycle_probe == next)
            return OS_ERR_BAD_FORMAT;
    }
    cursor->cluster = next;
    cursor->index++;
    return 0;
}

static int fat_commit_file_entry(fat32_info_t *fs, inode_t *inode, uint32_t cluster, uint32_t size,
                                 uint8_t *scratch)
{
    if (fat_has_error(fs) || inode->ino == 1 ||
        inode->ino >= (uint64_t)fs->device->total_blocks * fs->sector_size || inode->ino % 32)
        return OS_ERR_IO;
    uint64_t lba = inode->ino / fs->sector_size;
    uint32_t offset = inode->ino % fs->sector_size;
    int result = fat_read_sector(fs, lba, scratch);
    if (result < 0)
        return result;
    uint8_t *de = scratch + offset;
    if (de[0] == 0 || de[0] == 0xe5 || de[11] == FAT32_ATTR_LFN || (de[11] & FAT32_ATTR_DIR))
        return OS_ERR_BAD_FORMAT;
    de[20] = cluster >> 16;
    de[21] = cluster >> 24;
    de[26] = cluster;
    de[27] = cluster >> 8;
    de[28] = size;
    de[29] = size >> 8;
    de[30] = size >> 16;
    de[31] = size >> 24;
    fat_stamp_entry(de, false);
    result = partition_write_fs(fs->device, lba, 1, scratch);
    if (result < 0)
        fat_mark_error(fs);
    else {
        fat32_node_t *node = inode->private_data;
        node->mtime_sec = fat_time_decode(fat16(de + 24), fat16(de + 22));
        node->atime_sec = fat_time_decode(fat16(de + 18), 0);
    }
    return result;
}

static int fat_cluster_sector(const fat32_info_t *fs, uint32_t cluster, uint32_t within,
                              uint64_t *lba)
{
    if (!fat_cluster_valid(fs, cluster) || within >= fs->sectors_per_cluster)
        return OS_ERR_BAD_FORMAT;
    uint64_t at =
        (uint64_t)fs->data_start + (uint64_t)(cluster - 2) * fs->sectors_per_cluster + within;
    if (at >= fs->device->total_blocks)
        return OS_ERR_BAD_FORMAT;
    *lba = at;
    return 0;
}

static int fat_iter_load(const fat32_info_t *fs, fat32_iter_t *it)
{
    uint64_t lba;
    int result = fat_cluster_sector(fs, it->cluster, it->sector_in_cluster, &lba);
    return result < 0 ? result : fat_read_sector(fs, lba, it->sector);
}

static int fat_iter_init(const fat32_info_t *fs, fat32_iter_t *it, uint32_t cluster)
{
    memset(it, 0, sizeof(*it));
    if (!fat_cluster_valid(fs, cluster))
        return OS_ERR_BAD_FORMAT;
    it->sector = kmalloc(fs->sector_size);
    if (!it->sector)
        return OS_ERR_NO_MEMORY;
    it->cluster = it->cycle_probe = cluster;
    int result = fat_iter_load(fs, it);
    if (result < 0) {
        kfree(it->sector);
        it->sector = NULL;
    }
    return result;
}

static int fat_iter_advance(const fat32_info_t *fs, fat32_iter_t *it)
{
    it->slot++;
    if (it->slot % (fs->sector_size / 32U))
        return 0;
    it->sector_in_cluster++;
    if (it->sector_in_cluster < fs->sectors_per_cluster)
        return fat_iter_load(fs, it);
    it->sector_in_cluster = 0;
    if (++it->cluster_steps > fs->cluster_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t next;
    int result = fat_next(fs, it->cluster, it->sector, &next);
    if (result < 0)
        return result;
    if (!next) {
        it->ended = true;
        return 0;
    }
    it->cluster = next;
    /* Floyd detection bounds a corrupt short cycle without reading the
     * entire FAT or allocating one bit per cluster. */
    for (unsigned step = 0; step < 2 && it->cycle_probe; step++) {
        result = fat_next(fs, it->cycle_probe, it->sector, &it->cycle_probe);
        if (result < 0)
            return result;
    }
    if (it->cycle_probe && it->cycle_probe == it->cluster)
        return OS_ERR_BAD_FORMAT;
    return fat_iter_load(fs, it);
}

static uint8_t fat_sfn_checksum(const uint8_t *sfn)
{
    uint8_t sum = 0;
    for (unsigned i = 0; i < 11; i++)
        sum = (uint8_t)(((sum & 1) ? 0x80 : 0) + (sum >> 1) + sfn[i]);
    return sum;
}

static int fat_append_utf8(char *out, size_t *used, uint32_t cp)
{
    uint8_t bytes[4];
    unsigned count;
    if (cp < 0x80) {
        bytes[0] = cp;
        count = 1;
    } else if (cp < 0x800) {
        bytes[0] = 0xc0 | (cp >> 6);
        bytes[1] = 0x80 | (cp & 0x3f);
        count = 2;
    } else if (cp < 0x10000) {
        if (cp >= 0xd800 && cp <= 0xdfff)
            return OS_ERR_INVALID_ENCODING;
        bytes[0] = 0xe0 | (cp >> 12);
        bytes[1] = 0x80 | ((cp >> 6) & 0x3f);
        bytes[2] = 0x80 | (cp & 0x3f);
        count = 3;
    } else if (cp <= 0x10ffff) {
        bytes[0] = 0xf0 | (cp >> 18);
        bytes[1] = 0x80 | ((cp >> 12) & 0x3f);
        bytes[2] = 0x80 | ((cp >> 6) & 0x3f);
        bytes[3] = 0x80 | (cp & 0x3f);
        count = 4;
    } else
        return OS_ERR_INVALID_ENCODING;
    if (*used + count > MAX_NAME)
        return OS_ERR_NAME_TOO_LONG;
    memcpy(out + *used, bytes, count);
    *used += count;
    return 0;
}

static int fat_lfn_name(const fat32_iter_t *it, char *name)
{
    size_t used = 0;
    bool ended = false;
    unsigned units = it->lfn_count * 13U;
    for (unsigned i = 0; i < units; i++) {
        uint16_t unit = it->lfn[i];
        if (unit == 0) {
            ended = true;
            continue;
        }
        if (unit == 0xffff) {
            if (!ended)
                return OS_ERR_BAD_FORMAT;
            continue;
        }
        if (ended)
            return OS_ERR_BAD_FORMAT;
        uint32_t cp = unit;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (++i >= units)
                return OS_ERR_INVALID_ENCODING;
            uint16_t low = it->lfn[i];
            if (low < 0xdc00 || low > 0xdfff)
                return OS_ERR_INVALID_ENCODING;
            cp = 0x10000U + (((uint32_t)unit - 0xd800U) << 10) + (low - 0xdc00U);
        } else if (unit >= 0xdc00 && unit <= 0xdfff)
            return OS_ERR_INVALID_ENCODING;
        if (cp == '/' || cp == '\\')
            return OS_ERR_BAD_FORMAT;
        int result = fat_append_utf8(name, &used, cp);
        if (result < 0)
            return result;
    }
    if (!used)
        return OS_ERR_BAD_FORMAT;
    name[used] = 0;
    return 0;
}

static int fat_sfn_name(const uint8_t *de, char *name)
{
    size_t used = 0;
    for (unsigned section = 0; section < 2; section++) {
        unsigned begin = section ? 8 : 0, end = section ? 11 : 8;
        while (end > begin && de[end - 1] == ' ')
            end--;
        if (section && end > begin)
            name[used++] = '.';
        for (unsigned i = begin; i < end; i++) {
            uint8_t c = de[i];
            if (c < 0x20 || c >= 0x80 || c == '/' || c == '\\')
                return OS_ERR_INVALID_ENCODING; /* OEM codepage is unknown. */
            if ((de[12] & (section ? 0x10 : 0x08)) && c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            name[used++] = c;
        }
    }
    if (!used)
        return OS_ERR_BAD_FORMAT;
    name[used] = 0;
    return 0;
}

static int fat_iter_next(const fat32_info_t *fs, fat32_iter_t *it, fat32_entry_t *entry)
{
    while (!it->ended) {
        uint32_t offset = (it->slot % (fs->sector_size / 32U)) * 32U;
        const uint8_t *de = it->sector + offset;
        uint64_t slot_ino = (uint64_t)fs->data_start * fs->sector_size +
                            (uint64_t)(it->cluster - 2) * fs->cluster_bytes +
                            (uint64_t)it->sector_in_cluster * fs->sector_size + offset;
        if (de[0] == 0)
            return it->lfn_count ? OS_ERR_BAD_FORMAT : 0;
        if (de[0] == 0xe5) {
            it->lfn_count = it->lfn_expected = 0;
        } else if (de[11] == FAT32_ATTR_LFN) {
            uint8_t ord = de[0] & 0x1f;
            if (ord == 0 || ord > FAT32_LFN_SLOTS || (de[0] & 0xa0) || de[12] || fat16(de + 26))
                return OS_ERR_BAD_FORMAT;
            if (de[0] & 0x40) {
                if (it->lfn_count)
                    return OS_ERR_BAD_FORMAT;
                it->lfn_count = it->lfn_expected = ord;
                it->lfn_checksum = de[13];
            }
            if (!it->lfn_count || ord != it->lfn_expected || de[13] != it->lfn_checksum)
                return OS_ERR_BAD_FORMAT;
            static const uint8_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
            for (unsigned i = 0; i < 13; i++)
                it->lfn[(ord - 1) * 13U + i] = fat16(de + offsets[i]);
            it->lfn_slots[it->lfn_count - ord] = slot_ino;
            it->lfn_expected--;
        } else {
            if (it->lfn_count && (it->lfn_expected || fat_sfn_checksum(de) != it->lfn_checksum))
                return OS_ERR_BAD_FORMAT;
            bool visible = !(de[11] & FAT32_ATTR_VOLUME);
            bool dot_entry = false;
            if (visible) {
                int result =
                    it->lfn_count ? fat_lfn_name(it, entry->name) : fat_sfn_name(de, entry->name);
                if (result < 0)
                    return result;
                dot_entry = !strcmp(entry->name, ".") || !strcmp(entry->name, "..");
                entry->first_cluster = ((uint32_t)fat16(de + 20) << 16) | fat16(de + 26);
                entry->size = fat32(de + 28);
                entry->attrs = de[11];
                memcpy(entry->short_name, de, 11);
                memcpy(entry->raw_entry, de, 32);
                entry->lfn_count = it->lfn_count;
                if (it->lfn_count)
                    memcpy(entry->lfn_slots, it->lfn_slots, it->lfn_count * sizeof(uint64_t));
                entry->ino = slot_ino;
                if (!dot_entry && (entry->attrs & FAT32_ATTR_DIR) &&
                    !fat_cluster_valid(fs, entry->first_cluster))
                    return OS_ERR_BAD_FORMAT;
                if (!dot_entry && !(entry->attrs & FAT32_ATTR_DIR) && entry->size &&
                    !fat_cluster_valid(fs, entry->first_cluster))
                    return OS_ERR_BAD_FORMAT;
                if (!dot_entry && !(entry->attrs & FAT32_ATTR_DIR) &&
                    (uint64_t)entry->size > (uint64_t)fs->cluster_count * fs->cluster_bytes)
                    return OS_ERR_BAD_FORMAT;
            }
            it->lfn_count = it->lfn_expected = 0;
            int advance = fat_iter_advance(fs, it);
            if (advance < 0)
                return advance;
            if (visible && !dot_entry)
                return 1;
            continue;
        }
        int advance = fat_iter_advance(fs, it);
        if (advance < 0)
            return advance;
    }
    return it->lfn_count ? OS_ERR_BAD_FORMAT : 0;
}

/* Different spellings of the same FAT name may create distinct dentries.
 * Active inodes are therefore interned by their on-disk short-entry offset. */
#define FAT_INODE_BUCKETS 64U
static mutex_t fat_inode_cache_lock = {
    .wait_queue = LIST_HEAD_INIT(fat_inode_cache_lock.wait_queue),
};
static list_head_t fat_inode_cache[FAT_INODE_BUCKETS];
static bool fat_inode_cache_ready;

static list_head_t *fat_inode_bucket(super_block_t *sb, uint64_t ino)
{
    if (!fat_inode_cache_ready) {
        for (unsigned i = 0; i < FAT_INODE_BUCKETS; i++)
            INIT_LIST_HEAD(&fat_inode_cache[i]);
        fat_inode_cache_ready = true;
    }
    return &fat_inode_cache[(((uintptr_t)sb >> 4) ^ ino) & (FAT_INODE_BUCKETS - 1)];
}

static inode_t *fat_inode_find(super_block_t *sb, uint64_t ino)
{
    list_head_t *pos;
    list_for_each(pos, fat_inode_bucket(sb, ino))
    {
        inode_t *inode = container_of(pos, inode_t, lru_node);
        if (inode->sb == sb && inode->ino == ino)
            return inode;
    }
    return NULL;
}

static bool fat_inode_try_get(inode_t *inode)
{
    int refs = atomic_read(&inode->refcount);
    while (refs > 0) {
        if (refs == INT32_MAX)
            halt();
        int old = atomic_cmpxchg(&inode->refcount, refs, refs + 1);
        if (old == refs)
            return true;
        refs = old;
    }
    return false;
}

static inode_t *fat_inode_publish(inode_t *candidate)
{
    for (;;) {
        mutex_lock(&fat_inode_cache_lock);
        inode_t *existing = fat_inode_find(candidate->sb, candidate->ino);
        if (!existing) {
            list_add_tail(&candidate->lru_node, fat_inode_bucket(candidate->sb, candidate->ino));
            mutex_unlock(&fat_inode_cache_lock);
            return candidate;
        }
        if (fat_inode_try_get(existing)) {
            mutex_unlock(&fat_inode_cache_lock);
            kfree(candidate->private_data);
            kfree(candidate);
            return existing;
        }
        mutex_unlock(&fat_inode_cache_lock);
        __asm__ __volatile__("pause");
    }
}

static int fat_free_chain(fat32_info_t *fs, uint32_t first, uint8_t *scratch);

static int fat_node_delete(inode_t *inode)
{
    mutex_lock(&fat_inode_cache_lock);
    list_del_init(&inode->lru_node);
    mutex_unlock(&fat_inode_cache_lock);
    fat32_node_t *node = inode->private_data;
    if (atomic_read(&inode->link_count) == 0 && node->first_cluster) {
        fat32_info_t *fs = inode->sb->private_data;
        uint8_t *scratch = kmalloc(fs->sector_size);
        if (!scratch)
            fat_mark_error(fs);
        else {
            mutex_lock(&fs->io_lock);
            if (fat_free_chain(fs, node->first_cluster, scratch) < 0)
                fat_mark_error(fs);
            mutex_unlock(&fs->io_lock);
            kfree(scratch);
        }
    }
    kfree(inode->private_data);
    inode->private_data = NULL;
    return 0;
}

static int fat_lookup(inode_t *dir, dentry_t *dentry);
static int fat_create(inode_t *dir, dentry_t *dentry, int mode);
static int fat_mkdir(inode_t *dir, dentry_t *dentry, int mode);
static int fat_unlink(inode_t *dir, dentry_t *dentry);
static int fat_rmdir(inode_t *dir, dentry_t *dentry);
static int fat_rename(inode_t *old_dir, dentry_t *old_dentry, inode_t *new_dir,
                      const char *new_name);
static ssize_t fat_read(file_t *file, char *buf, size_t len, int64_t *pos);
static int fat_readdir(file_t *file, struct dirent *out, unsigned count);
static int fat_cluster_at(const fat32_info_t *fs, uint32_t start, uint32_t index, uint8_t *scratch,
                          uint32_t *cluster);
static int fat_open(UNUSED inode_t *inode, file_t *file)
{
    if (!S_ISDIR(file->inode->mode))
        return 0;
    if ((file->flags & O_ACCMODE) != O_RDONLY)
        return OS_ERR_READ_ONLY;
    fat32_iter_t *it = kmalloc(sizeof(*it));
    if (!it)
        return OS_ERR_NO_MEMORY;
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    mutex_lock(&fs->io_lock);
    int result = fat_iter_init(fs, it, node->first_cluster);
    mutex_unlock(&fs->io_lock);
    if (result < 0) {
        kfree(it);
        return result;
    }
    file->private_data = it;
    return 0;
}

static int fat_release(UNUSED inode_t *inode, file_t *file)
{
    fat32_iter_t *it = file->private_data;
    if (it) {
        if (it->sector)
            kfree(it->sector);
        kfree(it);
        file->private_data = NULL;
    }
    return 0;
}

static ssize_t fat_write(file_t *file, const char *buf, size_t len, int64_t *pos)
{
    if (!pos || *pos < 0 || !S_ISREG(file->inode->mode))
        return OS_ERR_INVALID;
    if (!len)
        return 0;
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    if (node->attrs & FAT32_ATTR_READ_ONLY)
        return OS_ERR_READ_ONLY;
    if ((uint64_t)*pos > file->inode->size)
        return OS_ERR_UNSUPPORTED; /* Sparse extension is a later step. */
    if ((uint64_t)*pos >= UINT32_MAX)
        return OS_ERR_TOO_LARGE;
    if (len > UINT32_MAX - (uint64_t)*pos)
        len = UINT32_MAX - (uint64_t)*pos;
    uint8_t *sector = kmalloc(fs->sector_size);
    if (!sector)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    size_t done = 0;
    int error = 0;
    if (fat_has_error(fs)) {
        error = OS_ERR_IO;
        goto write_done;
    }
    uint32_t old_size = file->inode->size;
    if (old_size && !node->first_cluster) {
        error = OS_ERR_BAD_FORMAT;
        goto write_done;
    }
    uint32_t old_clusters = (old_size + (uint64_t)fs->cluster_bytes - 1) / fs->cluster_bytes;
    fat_chain_cursor_t cursor;
    error = fat_chain_start(fs, node, sector, &cursor);
    if (error < 0)
        goto write_done;
    while (done < len) {
        uint64_t offset = (uint64_t)*pos + done;
        uint32_t wanted = offset / fs->cluster_bytes;
        while (cursor.index < wanted) {
            error = fat_chain_advance(fs, &cursor, old_clusters, sector);
            if (error < 0)
                break;
        }
        if (error < 0)
            break;
        uint32_t within = offset % fs->cluster_bytes;
        uint64_t lba;
        error = fat_cluster_sector(fs, cursor.cluster, within / fs->sector_size, &lba);
        if (error < 0)
            break;
        uint32_t in_sector = within % fs->sector_size;
        size_t take = fs->sector_size - in_sector;
        if (take > len - done)
            take = len - done;
        if (in_sector || take != fs->sector_size) {
            error = fat_read_sector(fs, lba, sector);
            if (error < 0)
                break;
        }
        memcpy(sector + in_sector, buf + done, take);
        error = partition_write_fs(fs->device, lba, 1, sector);
        if (error < 0)
            break;
        done += take;
    }
    if (done) {
        uint32_t new_size = (uint64_t)*pos + done > old_size ? (uint64_t)*pos + done : old_size;
        int committed = node->unlinked ? 0
                                       : fat_commit_file_entry(fs, file->inode, node->first_cluster,
                                                               new_size, sector);
        if (committed < 0)
            error = committed;
        else {
            file->inode->size = new_size;
            if (node->unlinked)
                node->mtime_sec = (int64_t)get_time();
        }
    }
write_done:
    mutex_unlock(&fs->io_lock);
    kfree(sector);
    if (error < 0 && fat_has_error(fs))
        return error;
    *pos += done;
    return done ? (ssize_t)done : error;
}

static int fat_free_chain(fat32_info_t *fs, uint32_t first, uint8_t *scratch)
{
    uint32_t current = first;
    for (uint32_t steps = 0; current && steps < fs->cluster_count; steps++) {
        uint32_t next;
        int result = fat_next(fs, current, scratch, &next);
        if (result < 0)
            return result;
        result = fat_set_entry(fs, current, 0, scratch);
        if (result < 0)
            return result;
        if (current < fs->next_free)
            fs->next_free = current;
        result = fat_fsinfo_change(fs, 1, scratch);
        if (result < 0)
            return result;
        current = next;
    }
    return current ? OS_ERR_BAD_FORMAT : 0;
}

static int fat_validate_chain(const fat32_info_t *fs, uint32_t first, uint8_t *scratch)
{
    if (!fat_cluster_valid(fs, first))
        return OS_ERR_BAD_FORMAT;
    uint32_t current = first, cycle_probe = first;
    for (uint32_t steps = 0; steps < fs->cluster_count; steps++) {
        int result = fat_next(fs, current, scratch, &current);
        if (result < 0)
            return result;
        if (!current)
            return 0;
        for (unsigned i = 0; i < 2 && cycle_probe; i++) {
            result = fat_next(fs, cycle_probe, scratch, &cycle_probe);
            if (result < 0)
                return result;
        }
        if (cycle_probe && cycle_probe == current)
            return OS_ERR_BAD_FORMAT;
    }
    return OS_ERR_BAD_FORMAT;
}

static int fat_zero_cluster_range(fat32_info_t *fs, uint32_t cluster, uint32_t from, uint32_t to,
                                  uint8_t *scratch)
{
    while (from < to) {
        uint32_t sector_index = from / fs->sector_size;
        uint32_t offset = from % fs->sector_size;
        uint32_t count = fs->sector_size - offset;
        if (count > to - from)
            count = to - from;
        uint64_t lba;
        int result = fat_cluster_sector(fs, cluster, sector_index, &lba);
        if (result < 0)
            return result;
        if (offset || count != fs->sector_size) {
            result = fat_read_sector(fs, lba, scratch);
            if (result < 0)
                return result;
        }
        memset(scratch + offset, 0, count);
        result = partition_write_fs(fs->device, lba, 1, scratch);
        if (result < 0)
            return result;
        from += count;
    }
    return 0;
}

static int fat_extend_file(inode_t *inode, uint32_t size)
{
    fat32_info_t *fs = inode->sb->private_data;
    fat32_node_t *node = inode->private_data;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    int result = fat_has_error(fs) ? OS_ERR_IO : 0;
    if (result < 0)
        goto extend_done;
    uint32_t old_size = inode->size;
    uint32_t old_clusters = (old_size + (uint64_t)fs->cluster_bytes - 1) / fs->cluster_bytes;
    if (old_size && !node->first_cluster) {
        result = OS_ERR_BAD_FORMAT;
        goto extend_done;
    }
    fat_chain_cursor_t cursor;
    result = fat_chain_start(fs, node, scratch, &cursor);
    if (result < 0)
        goto extend_done;
    uint32_t needed = (size + (uint64_t)fs->cluster_bytes - 1) / fs->cluster_bytes;
    for (uint32_t index = 0; index < needed; index++) {
        if (index) {
            result = fat_chain_advance(fs, &cursor, old_clusters, scratch);
            if (result < 0)
                break;
        }
        uint64_t start = (uint64_t)index * fs->cluster_bytes;
        uint32_t from =
            old_size > start
                ? (old_size - start < fs->cluster_bytes ? old_size - start : fs->cluster_bytes)
                : 0;
        uint32_t to = size - start < fs->cluster_bytes ? size - start : fs->cluster_bytes;
        if (from < to) {
            result = fat_zero_cluster_range(fs, cursor.cluster, from, to, scratch);
            if (result < 0)
                break;
        }
    }
    if (result >= 0) {
        result = node->unlinked
                     ? 0
                     : fat_commit_file_entry(fs, inode, node->first_cluster, size, scratch);
        if (result >= 0) {
            inode->size = size;
            if (node->unlinked)
                node->mtime_sec = (int64_t)get_time();
        }
    }
    if (result < 0 && node->first_cluster && (old_size == 0 || cursor.extended))
        fat_mark_error(fs);
extend_done:
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_set_times(inode_t *inode, const iattr_t *attr)
{
    fat32_info_t *fs = inode->sb->private_data;
    fat32_node_t *node = inode->private_data;
    uint16_t access_date = 0, write_date = 0, write_time = 0, ignored;
    int result;
    if (attr->ia_valid & ATTR_ATIME) {
        result = fat_time_encode(attr->ia_atime_sec, &access_date, &ignored);
        if (result < 0)
            return result;
    }
    if (attr->ia_valid & ATTR_MTIME) {
        result = fat_time_encode(attr->ia_mtime_sec, &write_date, &write_time);
        if (result < 0)
            return result;
    }
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    if (fat_has_error(fs)) {
        result = OS_ERR_IO;
        goto times_done;
    }
    if (node->unlinked) {
        result = 0;
    } else {
        if (inode->ino == 1 || inode->ino % 32 ||
            inode->ino >= (uint64_t)fs->device->total_blocks * fs->sector_size) {
            result = OS_ERR_UNSUPPORTED;
            goto times_done;
        }
        uint64_t lba = inode->ino / fs->sector_size;
        uint32_t offset = inode->ino % fs->sector_size;
        result = fat_read_sector(fs, lba, scratch);
        if (result < 0)
            goto times_done;
        uint8_t *entry = scratch + offset;
        if (entry[0] == 0 || entry[0] == 0xe5 || entry[11] == FAT32_ATTR_LFN) {
            result = OS_ERR_BAD_FORMAT;
            goto times_done;
        }
        if (attr->ia_valid & ATTR_ATIME) {
            entry[18] = access_date;
            entry[19] = access_date >> 8;
        }
        if (attr->ia_valid & ATTR_MTIME) {
            entry[22] = write_time;
            entry[23] = write_time >> 8;
            entry[24] = write_date;
            entry[25] = write_date >> 8;
            entry[11] |= 0x20; /* Archive bit. */
        }
        result = partition_write_fs(fs->device, lba, 1, scratch);
        if (result < 0)
            fat_mark_error(fs);
    }
    if (result >= 0) {
        if (attr->ia_valid & ATTR_ATIME)
            node->atime_sec = fat_time_decode(access_date, 0);
        if (attr->ia_valid & ATTR_MTIME)
            node->mtime_sec = fat_time_decode(write_date, write_time);
    }
times_done:
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_setattr(inode_t *inode, iattr_t *attr)
{
    if (attr->ia_valid & (ATTR_ATIME | ATTR_MTIME)) {
        if (attr->ia_valid & ~(ATTR_ATIME | ATTR_MTIME))
            return OS_ERR_UNSUPPORTED;
        return fat_set_times(inode, attr);
    }
    if (attr->ia_valid != ATTR_SIZE || !S_ISREG(inode->mode))
        return OS_ERR_UNSUPPORTED;
    if (attr->ia_size < 0 || (uint64_t)attr->ia_size > UINT32_MAX)
        return OS_ERR_TOO_LARGE;
    fat32_info_t *fs = inode->sb->private_data;
    fat32_node_t *node = inode->private_data;
    if (node->attrs & FAT32_ATTR_READ_ONLY)
        return OS_ERR_READ_ONLY;
    uint32_t size = attr->ia_size;
    if (size > inode->size)
        return fat_extend_file(inode, size);
    if (size == inode->size && (size || !node->first_cluster))
        return 0;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    int result = fat_has_error(fs) ? OS_ERR_IO : 0;
    uint32_t first = node->first_cluster, tail = 0;
    if (result < 0)
        goto truncate_done;
    if (first) {
        result = fat_validate_chain(fs, first, scratch);
        if (result < 0)
            goto truncate_done;
    }
    if (size) {
        if (!fat_cluster_valid(fs, first)) {
            result = OS_ERR_BAD_FORMAT;
            goto truncate_done;
        }
        result = fat_cluster_at(fs, first, (size - 1) / fs->cluster_bytes, scratch, &tail);
        if (result < 0)
            goto truncate_done;
    }
    /* Publish the smaller size before releasing any cluster. If later FAT
     * writes fail, the old chain may leak space, but the file never points
     * at a cluster that another file can allocate. */
    result = node->unlinked ? 0 : fat_commit_file_entry(fs, inode, size ? first : 0, size, scratch);
    if (result < 0)
        goto truncate_done;
    inode->size = size;
    if (node->unlinked)
        node->mtime_sec = (int64_t)get_time();
    if (!size)
        node->first_cluster = 0;
    if (tail) {
        uint32_t next;
        result = fat_next(fs, tail, scratch, &next);
        if (result < 0)
            goto truncate_done;
        if (next) {
            result = fat_set_entry(fs, tail, FAT32_EOC, scratch);
            if (result < 0)
                goto truncate_done;
            result = fat_free_chain(fs, next, scratch);
        }
    } else if (first) {
        result = fat_free_chain(fs, first, scratch);
    }
truncate_done:
    if (result < 0 && inode->size == size)
        fat_mark_error(fs);
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_fsync(file_t *file)
{
    fat32_info_t *fs = file->inode->sb->private_data;
    int result = block_flush_disk(
        fs->device->type == BLOCK_PARTITION ? ((partition_t *)fs->device)->parent : fs->device);
    return fat_has_error(fs) ? OS_ERR_IO : result;
}

static inode_operations_t fat_iops = {
    .lookup = fat_lookup,
    .create = fat_create,
    .mkdir = fat_mkdir,
    .unlink = fat_unlink,
    .rmdir = fat_rmdir,
    .rename = fat_rename,
    .delete = fat_node_delete,
    .setattr = fat_setattr,
};

static file_operations_t fat_fops = {
    .read = fat_read,
    .write = fat_write,
    .open = fat_open,
    .release = fat_release,
    .fsync = fat_fsync,
    .readdir = fat_readdir,
};

static inode_t *fat_make_inode(super_block_t *sb, uint64_t ino, uint32_t cluster, uint32_t size,
                               uint8_t attrs, const uint8_t *entry)
{
    inode_t *inode = kmalloc(sizeof(*inode));
    if (!inode)
        return NULL;
    fat32_node_t *node = kmalloc(sizeof(*node));
    if (!node) {
        kfree(inode);
        return NULL;
    }
    memset(inode, 0, sizeof(*inode));
    memset(node, 0, sizeof(*node));
    node->first_cluster = cluster;
    node->attrs = attrs;
    if (entry) {
        node->ctime_sec = fat_time_decode(fat16(entry + 16), fat16(entry + 14));
        node->atime_sec = fat_time_decode(fat16(entry + 18), 0);
        node->mtime_sec = fat_time_decode(fat16(entry + 24), fat16(entry + 22));
    }
    inode->ino = ino;
    inode->mode = (attrs & FAT32_ATTR_DIR) ? S_IFDIR | 0777 : S_IFREG | 0666;
    if (attrs & FAT32_ATTR_READ_ONLY)
        inode->mode &= ~0222U;
    inode->size = size;
    inode->sb = sb;
    inode->private_data = node;
    inode->inode_ops = &fat_iops;
    inode->default_file_ops = &fat_fops;
    atomic_set(&inode->refcount, 1);
    atomic_set(&inode->link_count, 1);
    rwlock_init(&inode->i_meta_lock);
    mutex_init(&inode->i_data_lock);
    INIT_LIST_HEAD(&inode->lru_node);
    return fat_inode_publish(inode);
}

void fat32_fill_stat(const inode_t *inode, stat_t *stat)
{
    const fat32_node_t *node = inode->private_data;
    const fat32_info_t *fs = inode->sb->private_data;
    if (!node || !fs || !stat)
        return;
    stat->blksize = fs->cluster_bytes;
    uint64_t clusters = inode->size ? (inode->size + fs->cluster_bytes - 1) / fs->cluster_bytes
                        : node->first_cluster ? 1
                                              : 0;
    stat->blocks = clusters * fs->cluster_bytes / 512;
    stat->atime_sec = node->atime_sec;
    stat->mtime_sec = node->mtime_sec;
    stat->ctime_sec = node->ctime_sec;
}

static bool fat_name_equal(const char *a, const char *b)
{
    size_t len_a = strlen(a), len_b = strlen(b);
    size_t pos_a = 0, pos_b = 0;
    while (pos_a < len_a && pos_b < len_b) {
        uint32_t cp_a, cp_b;
        size_t step_a = os_utf8_decode((const unsigned char *)a + pos_a, len_a - pos_a, &cp_a);
        size_t step_b = os_utf8_decode((const unsigned char *)b + pos_b, len_b - pos_b, &cp_b);
        if (!step_a || !step_b || fat_simple_upper(cp_a) != fat_simple_upper(cp_b))
            return false;
        pos_a += step_a;
        pos_b += step_b;
    }
    return pos_a == len_a && pos_b == len_b;
}

typedef struct {
    uint64_t lba;
    uint32_t offset;
} fat_dir_slot_t;

static bool fat_sfn_char(uint8_t c)
{
    return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

/* VFS has already validated UTF-8 and the 255-byte name limit. FAT stores
 * long names as UTF-16 code units and excludes Windows-reserved characters. */
static int fat_encode_name(const char *name, uint16_t units[256], unsigned *unit_count,
                           uint8_t direct_sfn[11])
{
    size_t length = strlen(name);
    if (!length || length > MAX_NAME || name[length - 1] == '.' || name[length - 1] == ' ')
        return OS_ERR_INVALID;
    memset(direct_sfn, ' ', 11);
    bool direct = true, extension = false;
    unsigned base_count = 0, extension_count = 0, used = 0;
    for (size_t i = 0; i < length;) {
        uint32_t cp;
        size_t bytes = os_utf8_decode((const unsigned char *)name + i, length - i, &cp);
        if (!bytes || cp < 0x20 || cp == 0x7f || cp == '/' || cp == '\\' || cp == '"' ||
            cp == '*' || cp == ':' || cp == '<' || cp == '>' || cp == '?' || cp == '|' ||
            cp == 0xffff)
            return OS_ERR_INVALID;
        i += bytes;
        uint32_t original_cp = cp;
        if (cp > 0xffff) {
            if (used + 2 > 255)
                return OS_ERR_NAME_TOO_LONG;
            cp -= 0x10000;
            units[used++] = 0xd800 | (cp >> 10);
            units[used++] = 0xdc00 | (cp & 0x3ff);
        } else {
            if (used == 255)
                return OS_ERR_NAME_TOO_LONG;
            units[used++] = cp;
        }
        if (original_cp == '.' && !extension) {
            extension = true;
            if (!base_count)
                direct = false;
        } else if (original_cp == '.' || original_cp >= 0x80 || !fat_sfn_char(original_cp)) {
            direct = false;
        } else if (!extension) {
            if (base_count < 8)
                direct_sfn[base_count] = original_cp;
            if (++base_count > 8)
                direct = false;
        } else {
            if (extension_count < 3)
                direct_sfn[8 + extension_count] = original_cp;
            if (++extension_count > 3)
                direct = false;
        }
    }
    if (!base_count)
        direct = false;
    if (!direct)
        memset(direct_sfn, 0, 11);
    *unit_count = used;
    return 0;
}

static void fat_alias(uint32_t serial, const char *name, uint8_t sfn[11])
{
    static const char hex[] = "0123456789ABCDEF";
    memcpy(sfn, "OS000000   ", 11);
    for (unsigned i = 0; i < 6; i++)
        sfn[7 - i] = hex[(serial >> (i * 4)) & 15];
    const char *dot = NULL;
    for (const char *p = name; *p; p++)
        if (*p == '.')
            dot = p;
    if (!dot)
        return;
    unsigned n = 0;
    for (const char *p = dot + 1; *p && n < 3; p++) {
        uint8_t c = *p;
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        if (!fat_sfn_char(c))
            break;
        sfn[8 + n++] = c;
    }
}

/* Find consecutive directory entries, reserving one more zero terminator if
 * the run passes the original end marker. New directory clusters are zeroed
 * before the predecessor FAT entry is linked to them. */
static int fat_find_slots(fat32_info_t *fs, uint32_t start, unsigned needed,
                          fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2], bool *needs_terminator,
                          uint8_t *scratch)
{
    if (!fat_cluster_valid(fs, start) || needed > FAT32_LFN_SLOTS + 1)
        return OS_ERR_BAD_FORMAT;
    fat_chain_cursor_t cursor = {.cluster = start, .cycle_probe = start};
    unsigned run = 0;
    bool ended = false;
    for (;;) {
        for (uint32_t sector = 0; sector < fs->sectors_per_cluster; sector++) {
            uint64_t lba;
            int result = fat_cluster_sector(fs, cursor.cluster, sector, &lba);
            if (result < 0)
                return result;
            result = fat_read_sector(fs, lba, scratch);
            if (result < 0)
                return result;
            for (uint32_t off = 0; off < fs->sector_size; off += 32) {
                if (scratch[off] == 0)
                    ended = true;
                bool free = ended || scratch[off] == 0xe5;
                if (!free) {
                    run = 0;
                    continue;
                }
                slots[run++] = (fat_dir_slot_t){lba, off};
                if (run == needed && !ended) {
                    *needs_terminator = false;
                    return 0;
                }
                if (run == needed + 1 && ended) {
                    *needs_terminator = true;
                    return 0;
                }
            }
        }
        int result = fat_chain_advance(fs, &cursor, 0, scratch);
        if (result < 0)
            return result;
    }
}

static int fat_write_slot(fat32_info_t *fs, fat_dir_slot_t slot, const uint8_t entry[32],
                          uint8_t *scratch)
{
    int result = fat_read_sector(fs, slot.lba, scratch);
    if (result < 0)
        return result;
    memcpy(scratch + slot.offset, entry, 32);
    result = partition_write_fs(fs->device, slot.lba, 1, scratch);
    if (result < 0)
        fat_mark_error(fs);
    return result;
}

static void fat_lfn_entry(uint8_t entry[32], const uint16_t *units, unsigned total_units,
                          unsigned ordinal, unsigned count, uint8_t checksum)
{
    static const uint8_t offsets[13] = {1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30};
    memset(entry, 0xff, 32);
    entry[0] = ordinal | (ordinal == count ? 0x40 : 0);
    entry[11] = FAT32_ATTR_LFN;
    entry[12] = 0;
    entry[13] = checksum;
    entry[26] = entry[27] = 0;
    for (unsigned i = 0; i < 13; i++) {
        unsigned index = (ordinal - 1) * 13 + i;
        uint16_t value = index < total_units ? units[index] : index == total_units ? 0 : 0xffff;
        entry[offsets[i]] = value;
        entry[offsets[i] + 1] = value >> 8;
    }
}

/* Caller holds io_lock. The name check includes aliases that are hidden by
 * VFAT long entries, so a new name cannot shadow an existing short alias. */
static int fat_prepare_name(fat32_info_t *fs, fat32_node_t *parent, const char *name,
                            uint16_t units[256], unsigned *unit_count, uint8_t sfn[11],
                            unsigned *lfn_count, fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2],
                            bool *terminator, uint8_t *scratch)
{
    int result = fat_encode_name(name, units, unit_count, sfn);
    if (result < 0)
        return result;
    bool long_name = !sfn[0];
    *lfn_count = long_name ? (*unit_count + 12) / 13 : 0;
    for (uint32_t serial = 1; serial <= 0xffffff; serial++) {
        if (long_name)
            fat_alias(serial, name, sfn);
        uint8_t alias_entry[32] = {0};
        memcpy(alias_entry, sfn, 11);
        char alias_name[13];
        result = fat_sfn_name(alias_entry, alias_name);
        if (result < 0)
            return result;
        fat32_iter_t it;
        result = fat_iter_init(fs, &it, parent->first_cluster);
        if (result < 0)
            return result;
        fat32_entry_t found;
        bool used = false;
        while ((result = fat_iter_next(fs, &it, &found)) > 0) {
            if (fat_name_equal(found.name, name)) {
                result = OS_ERR_EXISTS;
                break;
            }
            if (!memcmp(found.short_name, sfn, 11) || fat_name_equal(found.name, alias_name))
                used = true;
        }
        kfree(it.sector);
        if (result < 0)
            return result;
        if (!used)
            break;
        if (!long_name)
            return OS_ERR_EXISTS;
        if (serial == 0xffffff)
            return OS_ERR_NO_SPACE;
    }
    return fat_find_slots(fs, parent->first_cluster, *lfn_count + 1, slots, terminator, scratch);
}

static int fat_publish_name(fat32_info_t *fs, const uint16_t *units, unsigned unit_count,
                            const uint8_t sfn[11], unsigned lfn_count,
                            const fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2], bool terminator,
                            const uint8_t short_entry[32], uint8_t *scratch)
{
    uint8_t entry[32];
    int result = 0;
    if (terminator) {
        memset(entry, 0, sizeof(entry));
        result = fat_write_slot(fs, slots[lfn_count + 1], entry, scratch);
    }
    uint8_t checksum = fat_sfn_checksum(sfn);
    for (unsigned i = 0; result >= 0 && i < lfn_count; i++) {
        fat_lfn_entry(entry, units, unit_count, lfn_count - i, lfn_count, checksum);
        result = fat_write_slot(fs, slots[i], entry, scratch);
    }
    if (result >= 0)
        result = fat_write_slot(fs, slots[lfn_count], short_entry, scratch);
    return result;
}

static void fat_set_entry_cluster(uint8_t *entry, uint32_t cluster)
{
    entry[20] = cluster >> 16;
    entry[21] = cluster >> 24;
    entry[26] = cluster;
    entry[27] = cluster >> 8;
}

static void fat_stamp_entry(uint8_t *entry, bool created)
{
    uint16_t date, time;
    if (fat_time_encode((int64_t)get_time(), &date, &time) < 0) {
        date = 0x21; /* 1980-01-01 before the clock has been set. */
        time = 0;
    }
    entry[22] = time;
    entry[23] = time >> 8;
    entry[24] = date;
    entry[25] = date >> 8;
    entry[18] = date;
    entry[19] = date >> 8;
    if (created) {
        entry[14] = time;
        entry[15] = time >> 8;
        entry[16] = date;
        entry[17] = date >> 8;
    }
}

static int fat_init_directory(fat32_info_t *fs, uint32_t cluster, uint32_t parent_cluster,
                              uint8_t *scratch)
{
    uint64_t lba;
    int result = fat_cluster_sector(fs, cluster, 0, &lba);
    if (result < 0)
        return result;
    memset(scratch, 0, fs->sector_size);
    memcpy(scratch, ".          ", 11);
    scratch[11] = FAT32_ATTR_DIR;
    fat_stamp_entry(scratch, true);
    fat_set_entry_cluster(scratch, cluster);
    memcpy(scratch + 32, "..         ", 11);
    scratch[43] = FAT32_ATTR_DIR;
    fat_stamp_entry(scratch + 32, true);
    fat_set_entry_cluster(scratch + 32, parent_cluster == fs->root_cluster ? 0 : parent_cluster);
    result = partition_write_fs(fs->device, lba, 1, scratch);
    if (result < 0)
        fat_mark_error(fs);
    return result;
}

static int fat_create_entry(inode_t *dir, dentry_t *dentry, bool directory)
{
    fat32_info_t *fs = dir->sb->private_data;
    fat32_node_t *parent = dir->private_data;
    if (!S_ISDIR(dir->mode))
        return OS_ERR_NOT_DIR;
    if (parent->attrs & FAT32_ATTR_READ_ONLY)
        return OS_ERR_READ_ONLY;
    uint16_t units[256];
    uint8_t sfn[11];
    unsigned unit_count, lfn_count;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    int result = 0;
    if (fat_has_error(fs)) {
        result = OS_ERR_IO;
        goto done;
    }
    fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2];
    bool terminator;
    result = fat_prepare_name(fs, parent, dentry->name, units, &unit_count, sfn, &lfn_count, slots,
                              &terminator, scratch);
    if (result < 0)
        goto done;
    uint32_t first_cluster = 0;
    if (directory) {
        result = fat_allocate_cluster(fs, scratch, &first_cluster);
        if (result < 0)
            goto done;
        result = fat_init_directory(fs, first_cluster, parent->first_cluster, scratch);
        if (result < 0) {
            if (!fat_has_error(fs) && fat_free_chain(fs, first_cluster, scratch) < 0)
                fat_mark_error(fs);
            goto done;
        }
    }
    uint64_t ino = slots[lfn_count].lba * fs->sector_size + slots[lfn_count].offset;
    uint8_t attrs = directory ? FAT32_ATTR_DIR : 0x20;
    uint8_t entry[32] = {0};
    memcpy(entry, sfn, 11);
    entry[11] = attrs;
    fat_stamp_entry(entry, true);
    fat_set_entry_cluster(entry, first_cluster);
    inode_t *child = fat_make_inode(dir->sb, ino, first_cluster, 0, attrs, entry);
    if (!child) {
        if (first_cluster && fat_free_chain(fs, first_cluster, scratch) < 0)
            fat_mark_error(fs);
        result = OS_ERR_NO_MEMORY;
        goto done;
    }
    result =
        fat_publish_name(fs, units, unit_count, sfn, lfn_count, slots, terminator, entry, scratch);
    if (result < 0) {
        /* A failed metadata write may have reached the device; require an
         * offline check instead of trying an unsafe in-place rollback. */
        fat_mark_error(fs);
        inode_put(child);
        goto done;
    }
    dentry->inode = child;
done:
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_create(inode_t *dir, dentry_t *dentry, UNUSED int mode)
{
    return fat_create_entry(dir, dentry, false);
}

static int fat_mkdir(inode_t *dir, dentry_t *dentry, UNUSED int mode)
{
    return fat_create_entry(dir, dentry, true);
}

static int fat_delete_slot(fat32_info_t *fs, uint64_t ino, bool long_slot, uint8_t *scratch)
{
    if (ino >= (uint64_t)fs->device->total_blocks * fs->sector_size || ino % 32)
        return OS_ERR_BAD_FORMAT;
    uint64_t lba = ino / fs->sector_size;
    uint32_t offset = ino % fs->sector_size;
    int result = fat_read_sector(fs, lba, scratch);
    if (result < 0)
        return result;
    uint8_t *entry = scratch + offset;
    if (entry[0] == 0 || entry[0] == 0xe5 || ((entry[11] == FAT32_ATTR_LFN) != long_slot))
        return OS_ERR_BAD_FORMAT;
    entry[0] = 0xe5;
    result = partition_write_fs(fs->device, lba, 1, scratch);
    if (result < 0)
        fat_mark_error(fs);
    return result;
}

static int fat_remove_entry(inode_t *dir, dentry_t *dentry, bool directory)
{
    if (!dentry->inode)
        return OS_ERR_NOT_FOUND;
    if (S_ISDIR(dentry->inode->mode) != directory)
        return directory ? OS_ERR_NOT_DIR : OS_ERR_IS_DIR;
    fat32_info_t *fs = dir->sb->private_data;
    fat32_node_t *parent = dir->private_data;
    fat32_node_t *node = dentry->inode->private_data;
    if (parent->attrs & FAT32_ATTR_READ_ONLY || node->attrs & FAT32_ATTR_READ_ONLY)
        return OS_ERR_READ_ONLY;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    int result = fat_has_error(fs) ? OS_ERR_IO : 0;
    if (result < 0)
        goto unlink_done;
    if (directory) {
        fat32_iter_t children;
        result = fat_iter_init(fs, &children, node->first_cluster);
        if (result < 0)
            goto unlink_done;
        fat32_entry_t child;
        result = fat_iter_next(fs, &children, &child);
        kfree(children.sector);
        if (result > 0)
            result = OS_ERR_NOT_EMPTY;
        if (result < 0)
            goto unlink_done;
    }
    fat32_iter_t it;
    result = fat_iter_init(fs, &it, parent->first_cluster);
    if (result < 0)
        goto unlink_done;
    fat32_entry_t found;
    while ((result = fat_iter_next(fs, &it, &found)) > 0) {
        if (found.ino == dentry->inode->ino)
            break;
    }
    kfree(it.sector);
    if (result == 0)
        result = OS_ERR_NOT_FOUND;
    if (result < 0)
        goto unlink_done;
    /* The short entry is the visibility point. The open inode retains its
     * clusters until its final reference drops; writes to it still work. */
    result = fat_delete_slot(fs, found.ino, false, scratch);
    if (result < 0)
        goto unlink_done;
    node->unlinked = true;
    mutex_lock(&fat_inode_cache_lock);
    list_del_init(&dentry->inode->lru_node);
    mutex_unlock(&fat_inode_cache_lock);
    for (unsigned i = 0; i < found.lfn_count; i++) {
        if (fat_delete_slot(fs, found.lfn_slots[i], true, scratch) < 0) {
            fat_mark_error(fs);
            break;
        }
    }
    result = 0; /* VFS must drop the name after the short entry is gone. */
unlink_done:
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_unlink(inode_t *dir, dentry_t *dentry)
{
    return fat_remove_entry(dir, dentry, false);
}

static int fat_rmdir(inode_t *dir, dentry_t *dentry)
{
    return fat_remove_entry(dir, dentry, true);
}

static int fat_update_dotdot(fat32_info_t *fs, uint32_t cluster, uint32_t parent_cluster,
                             uint8_t *scratch)
{
    uint64_t lba;
    int result = fat_cluster_sector(fs, cluster, 0, &lba);
    if (result < 0)
        return result;
    result = fat_read_sector(fs, lba, scratch);
    if (result < 0)
        return result;
    if (memcmp(scratch, ".          ", 11) || memcmp(scratch + 32, "..         ", 11) ||
        scratch[11] != FAT32_ATTR_DIR || scratch[43] != FAT32_ATTR_DIR)
        return OS_ERR_BAD_FORMAT;
    fat_set_entry_cluster(scratch + 32, parent_cluster == fs->root_cluster ? 0 : parent_cluster);
    result = partition_write_fs(fs->device, lba, 1, scratch);
    if (result < 0)
        fat_mark_error(fs);
    return result;
}

static int fat_remove_new_name(fat32_info_t *fs, const fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2],
                               unsigned lfn_count, uint8_t *scratch)
{
    uint64_t ino = slots[lfn_count].lba * fs->sector_size + slots[lfn_count].offset;
    int result = fat_delete_slot(fs, ino, false, scratch);
    for (unsigned i = 0; i < lfn_count; i++) {
        uint64_t lfn_ino = slots[i].lba * fs->sector_size + slots[i].offset;
        int removed = fat_delete_slot(fs, lfn_ino, true, scratch);
        if (removed < 0 && result >= 0)
            result = removed;
    }
    if (result < 0)
        fat_mark_error(fs);
    return result;
}

static int fat_rename(inode_t *old_dir, dentry_t *old_dentry, inode_t *new_dir,
                      const char *new_name)
{
    if (!old_dentry->inode || old_dir->sb != new_dir->sb)
        return OS_ERR_CROSS_DEVICE;
    fat32_info_t *fs = old_dir->sb->private_data;
    fat32_node_t *old_parent = old_dir->private_data;
    fat32_node_t *new_parent = new_dir->private_data;
    fat32_node_t *node = old_dentry->inode->private_data;
    if ((old_parent->attrs | new_parent->attrs) & FAT32_ATTR_READ_ONLY)
        return OS_ERR_READ_ONLY;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    int result = fat_has_error(fs) ? OS_ERR_IO : 0;
    if (result < 0)
        goto rename_done;
    fat32_iter_t it;
    result = fat_iter_init(fs, &it, old_parent->first_cluster);
    if (result < 0)
        goto rename_done;
    fat32_entry_t source;
    while ((result = fat_iter_next(fs, &it, &source)) > 0) {
        if (source.ino == old_dentry->inode->ino)
            break;
    }
    kfree(it.sector);
    if (result == 0)
        result = OS_ERR_NOT_FOUND;
    if (result < 0)
        goto rename_done;

    uint16_t units[256];
    uint8_t sfn[11];
    unsigned unit_count, lfn_count;
    fat_dir_slot_t slots[FAT32_LFN_SLOTS + 2];
    bool terminator;
    result = fat_prepare_name(fs, new_parent, new_name, units, &unit_count, sfn, &lfn_count, slots,
                              &terminator, scratch);
    if (result < 0)
        goto rename_done;

    uint8_t entry[32];
    result = fat_read_sector(fs, source.ino / fs->sector_size, scratch);
    if (result < 0)
        goto rename_done;
    memcpy(entry, scratch + source.ino % fs->sector_size, 32);
    if (entry[0] == 0 || entry[0] == 0xe5 || entry[11] == FAT32_ATTR_LFN) {
        result = OS_ERR_BAD_FORMAT;
        goto rename_done;
    }
    memcpy(entry, sfn, 11);
    result =
        fat_publish_name(fs, units, unit_count, sfn, lfn_count, slots, terminator, entry, scratch);
    if (result < 0) {
        fat_mark_error(fs);
        goto rename_done;
    }
    bool moved_directory = S_ISDIR(old_dentry->inode->mode) && old_dir != new_dir;
    if (moved_directory) {
        result = fat_update_dotdot(fs, node->first_cluster, new_parent->first_cluster, scratch);
        if (result < 0) {
            (void)fat_remove_new_name(fs, slots, lfn_count, scratch);
            goto rename_done;
        }
    }
    result = fat_delete_slot(fs, source.ino, false, scratch);
    if (result < 0) {
        if (moved_directory &&
            fat_update_dotdot(fs, node->first_cluster, old_parent->first_cluster, scratch) < 0)
            fat_mark_error(fs);
        (void)fat_remove_new_name(fs, slots, lfn_count, scratch);
        goto rename_done;
    }
    for (unsigned i = 0; i < source.lfn_count; i++) {
        if (fat_delete_slot(fs, source.lfn_slots[i], true, scratch) < 0) {
            fat_mark_error(fs);
            break;
        }
    }
    /* The directory entry offset is the FAT inode identity. Move its cache
     * key while io_lock still excludes reads, writes and other lookups. */
    mutex_lock(&fat_inode_cache_lock);
    list_del_init(&old_dentry->inode->lru_node);
    old_dentry->inode->ino = slots[lfn_count].lba * fs->sector_size + slots[lfn_count].offset;
    list_add_tail(&old_dentry->inode->lru_node,
                  fat_inode_bucket(old_dir->sb, old_dentry->inode->ino));
    mutex_unlock(&fat_inode_cache_lock);
    result = 0;
rename_done:
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    return result;
}

static int fat_lookup(inode_t *dir, dentry_t *dentry)
{
    fat32_info_t *fs = dir->sb->private_data;
    fat32_node_t *node = dir->private_data;
    fat32_iter_t it;
    mutex_lock(&fs->io_lock);
    int result = fat_iter_init(fs, &it, node->first_cluster);
    if (result < 0) {
        mutex_unlock(&fs->io_lock);
        return result;
    }
    fat32_entry_t found;
    while ((result = fat_iter_next(fs, &it, &found)) > 0) {
        if (!fat_name_equal(found.name, dentry->name))
            continue;
        inode_t *child = fat_make_inode(dir->sb, found.ino, found.first_cluster, found.size,
                                        found.attrs, found.raw_entry);
        if (!child) {
            result = OS_ERR_NO_MEMORY;
            break;
        }
        dentry->inode = child;
        dentry->in_mnt = dir->sb;
        kfree(it.sector);
        mutex_unlock(&fs->io_lock);
        return VFS_LOOKUP_FOUND;
    }
    kfree(it.sector);
    mutex_unlock(&fs->io_lock);
    return result < 0 ? result : VFS_LOOKUP_MISSING;
}

static int fat_readdir_locked(file_t *file, struct dirent *out, unsigned count)
{
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    fat32_iter_t *it = file->private_data;
    if (!it)
        return OS_ERR_INVALID;
    fat32_entry_t found;
    if (file->pos != it->visible_index) {
        if (it->sector)
            kfree(it->sector);
        int result = fat_iter_init(fs, it, node->first_cluster);
        if (result < 0)
            return result;
        while (it->visible_index < file->pos) {
            result = fat_iter_next(fs, it, &found);
            if (result <= 0)
                return result < 0 ? result : OS_ERR_INVALID;
            it->visible_index++;
        }
    }
    if (it->pending)
        found = it->pending_entry;
    else {
        int result = fat_iter_next(fs, it, &found);
        if (result <= 0)
            return result;
    }
    size_t length = strlen(found.name) + 1;
    uint16_t reclen = sizeof(*out) + length;
    if (reclen > count) {
        it->pending_entry = found;
        it->pending = true;
        return OS_ERR_INVALID;
    }
    out->d_ino = found.ino;
    out->d_reclen = reclen;
    out->d_type = (found.attrs & FAT32_ATTR_DIR) ? DT_DIR : DT_REG;
    memcpy(out->d_name, found.name, length);
    it->pending = false;
    file->pos = ++it->visible_index;
    return reclen;
}

static int fat_readdir(file_t *file, struct dirent *out, unsigned count)
{
    fat32_info_t *fs = file->inode->sb->private_data;
    mutex_lock(&fs->io_lock);
    int result = fat_readdir_locked(file, out, count);
    mutex_unlock(&fs->io_lock);
    return result;
}

static int fat_cluster_at(const fat32_info_t *fs, uint32_t start, uint32_t index, uint8_t *scratch,
                          uint32_t *cluster)
{
    if (!fat_cluster_valid(fs, start) || index >= fs->cluster_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t current = start, cycle_probe = start;
    for (uint32_t i = 0; i < index; i++) {
        int result = fat_next(fs, current, scratch, &current);
        if (result < 0)
            return result;
        if (!current)
            return OS_ERR_BAD_FORMAT;
        for (unsigned j = 0; j < 2 && cycle_probe; j++) {
            result = fat_next(fs, cycle_probe, scratch, &cycle_probe);
            if (result < 0)
                return result;
        }
        if (cycle_probe && current == cycle_probe)
            return OS_ERR_BAD_FORMAT;
    }
    *cluster = current;
    return 0;
}

static ssize_t fat_read(file_t *file, char *buf, size_t len, int64_t *pos)
{
    if (!pos || *pos < 0 || !S_ISREG(file->inode->mode))
        return OS_ERR_INVALID;
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    if ((uint64_t)*pos >= file->inode->size || !len)
        return 0;
    if (len > file->inode->size - (uint64_t)*pos)
        len = file->inode->size - (uint64_t)*pos;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    size_t done = 0;
    uint32_t cluster_index = (uint64_t)*pos / fs->cluster_bytes;
    uint32_t cluster = 0, cycle_probe = 0;
    int error = fat_cluster_at(fs, node->first_cluster, cluster_index, scratch, &cluster);
    if (error < 0) {
        mutex_unlock(&fs->io_lock);
        kfree(scratch);
        return error;
    }
    cycle_probe = cluster;
    while (done < len) {
        uint64_t offset = (uint64_t)*pos + done;
        uint32_t wanted = offset / fs->cluster_bytes;
        while (cluster_index < wanted) {
            error = fat_next(fs, cluster, scratch, &cluster);
            if (error < 0)
                break;
            if (!cluster) {
                error = OS_ERR_BAD_FORMAT;
                break;
            }
            cluster_index++;
            for (unsigned step = 0; step < 2 && cycle_probe; step++) {
                error = fat_next(fs, cycle_probe, scratch, &cycle_probe);
                if (error < 0)
                    break;
            }
            if (error < 0)
                break;
            if (cycle_probe && cluster == cycle_probe) {
                error = OS_ERR_BAD_FORMAT;
                break;
            }
        }
        if (error < 0)
            break;
        uint32_t within = offset % fs->cluster_bytes;
        uint64_t lba;
        error = fat_cluster_sector(fs, cluster, within / fs->sector_size, &lba);
        if (error < 0)
            break;
        error = fat_read_sector(fs, lba, scratch);
        if (error < 0)
            break;
        size_t take = fs->sector_size - within % fs->sector_size;
        if (take > len - done)
            take = len - done;
        memcpy(buf + done, scratch + within % fs->sector_size, take);
        done += take;
    }
    mutex_unlock(&fs->io_lock);
    kfree(scratch);
    *pos += done;
    return done ? (ssize_t)done : error;
}

static inode_t *fat_root(super_block_t *sb, int *error)
{
    *error = OS_ERR_BAD_FORMAT;
    if (!sb || !sb->part)
        return NULL;
    block_device_t *dev = &sb->part->device;
    if (dev->block_size < 512 || dev->block_size > 4096 ||
        (dev->block_size & (dev->block_size - 1)))
        return NULL;
    uint8_t *boot = kmalloc(dev->block_size);
    if (!boot) {
        *error = OS_ERR_NO_MEMORY;
        return NULL;
    }
    *error = partition_read(dev, 0, 1, boot);
    if (*error < 0) {
        kfree(boot);
        return NULL;
    }
    uint32_t bps = fat16(boot + 11);
    uint32_t spc = boot[13], reserved = fat16(boot + 14);
    uint32_t fats = boot[16], total16 = fat16(boot + 19);
    uint32_t fat16size = fat16(boot + 22);
    uint32_t total = total16 ? total16 : fat32(boot + 32);
    uint32_t fat_sectors = fat32(boot + 36);
    uint32_t root = fat32(boot + 44);
    uint32_t active = (fat16(boot + 40) & 0x80) ? (fat16(boot + 40) & 0x0f) : 0;
    *error = OS_ERR_BAD_FORMAT;
    if (boot[510] != 0x55 || boot[511] != 0xaa || bps != dev->block_size || !spc || spc > 128 ||
        (spc & (spc - 1)) || !reserved || !fats || fats > 2 || active >= fats || fat16(boot + 17) ||
        fat16size || !fat_sectors || fat16(boot + 42) || !total || total > dev->total_blocks ||
        total <= reserved + (uint64_t)fats * fat_sectors) {
        kfree(boot);
        return NULL;
    }
    fat32_info_t *fs = kmalloc(sizeof(*fs));
    if (!fs) {
        *error = OS_ERR_NO_MEMORY;
        kfree(boot);
        return NULL;
    }
    memset(fs, 0, sizeof(*fs));
    fs->device = dev;
    fs->sector_size = bps;
    fs->sectors_per_cluster = spc;
    fs->cluster_bytes = bps * spc;
    fs->fat_sectors = fat_sectors;
    fs->reserved_sectors = reserved;
    fs->fat_start = reserved + active * fat_sectors;
    fs->data_start = reserved + fats * fat_sectors;
    fs->cluster_count = (total - fs->data_start) / spc;
    fs->root_cluster = root;
    fs->next_free = 3;
    fs->fsinfo_sector = fat16(boot + 48);
    fs->backup_boot_sector = fat16(boot + 50);
    fs->fat_count = fats;
    fs->active_fat = active;
    mutex_init(&fs->io_lock);
    kfree(boot);
    if (fs->cluster_count < 65525 || fs->cluster_count > 0x0fffffeeU ||
        (uint64_t)(fs->cluster_count + 2) * 4 > (uint64_t)fat_sectors * bps ||
        !fat_cluster_valid(fs, root)) {
        kfree(fs);
        return NULL;
    }
    sb->private_data = fs;
    inode_t *inode = fat_make_inode(sb, 1, root, 0, FAT32_ATTR_DIR, NULL);
    if (!inode) {
        *error = OS_ERR_NO_MEMORY;
        sb->private_data = NULL;
        kfree(fs);
    } else
        *error = 0;
    return inode;
}

static void fat_put_super(super_block_t *sb)
{
    if (sb->private_data)
        kfree(sb->private_data);
    sb->private_data = NULL;
}

static int fat_sync(super_block_t *sb)
{
    fat32_info_t *fs = sb->private_data;
    return fs && fat_has_error(fs) ? OS_ERR_IO : 0;
}

super_operations_t fat32_super_ops = {
    .read_root_inode = fat_root,
    .sync_fs = fat_sync,
    .put_super = fat_put_super,
};
