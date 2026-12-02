/* FAT32 read-only mount. Disk offsets and directory positions are checked
 * before use; no FAT metadata is changed by this implementation. */
#include "fs/fat32.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "uerror.h"
#include "uconst.h"
#include "const.h"

#define FAT32_EOC 0x0ffffff8U
#define FAT32_BAD 0x0ffffff7U
#define FAT32_RESERVED 0x0ffffff0U
#define FAT32_ATTR_LFN 0x0fU
#define FAT32_ATTR_DIR 0x10U
#define FAT32_ATTR_VOLUME 0x08U
#define FAT32_LFN_SLOTS 20U

typedef struct {
    uint32_t sector_size, sectors_per_cluster, cluster_bytes;
    uint32_t fat_start, fat_sectors, data_start, cluster_count, root_cluster;
    block_device_t *device;
    mutex_t io_lock; /* Serializes sector read/modify/write across aliases. */
} fat32_info_t;

typedef struct {
    uint32_t first_cluster;
    uint8_t attrs;
} fat32_node_t;

typedef struct {
    uint64_t ino;
    uint32_t first_cluster, size;
    uint8_t attrs;
    char name[MAX_NAME + 1];
} fat32_entry_t;

typedef struct {
    uint32_t cluster, hare, cluster_steps, sector_in_cluster;
    uint64_t slot;
    uint64_t visible_index;
    uint8_t *sector;
    bool ended, pending;
    fat32_entry_t pending_entry;
    uint8_t lfn_checksum, lfn_expected, lfn_count;
    uint16_t lfn[FAT32_LFN_SLOTS * 13];
} fat32_iter_t;

static uint16_t fat16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t fat32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool fat_cluster_valid(const fat32_info_t *fs, uint32_t cluster)
{
    return cluster >= 2 && cluster - 2 < fs->cluster_count;
}

static int fat_read_sector(const fat32_info_t *fs, uint64_t sector, void *buf)
{
    if (sector >= fs->device->total_blocks) return OS_ERR_BAD_FORMAT;
    int result = partition_read(fs->device, sector, 1, buf);
    return result < 0 ? result : 0;
}

/* EOC is represented as zero only after the on-disk value is validated. */
static int fat_next(const fat32_info_t *fs, uint32_t cluster,
                    uint8_t *scratch, uint32_t *next)
{
    if (!fat_cluster_valid(fs, cluster)) return OS_ERR_BAD_FORMAT;
    uint64_t at = (uint64_t)cluster * 4;
    if (at + 4 > (uint64_t)fs->fat_sectors * fs->sector_size)
        return OS_ERR_BAD_FORMAT;
    int result = fat_read_sector(fs, fs->fat_start + at / fs->sector_size,
                                 scratch);
    if (result < 0) return result;
    uint32_t value = fat32(scratch + at % fs->sector_size) & 0x0fffffffU;
    if (value >= FAT32_EOC) { *next = 0; return 0; }
    if (value == 0 || value == 1 ||
        (value >= FAT32_RESERVED && value <= FAT32_BAD) ||
        !fat_cluster_valid(fs, value))
        return OS_ERR_BAD_FORMAT;
    *next = value;
    return 0;
}

static int fat_cluster_sector(const fat32_info_t *fs, uint32_t cluster,
                              uint32_t within, uint64_t *lba)
{
    if (!fat_cluster_valid(fs, cluster) || within >= fs->sectors_per_cluster)
        return OS_ERR_BAD_FORMAT;
    uint64_t at = (uint64_t)fs->data_start +
                  (uint64_t)(cluster - 2) * fs->sectors_per_cluster + within;
    if (at >= fs->device->total_blocks) return OS_ERR_BAD_FORMAT;
    *lba = at;
    return 0;
}

static int fat_iter_load(const fat32_info_t *fs, fat32_iter_t *it)
{
    uint64_t lba;
    int result = fat_cluster_sector(fs, it->cluster, it->sector_in_cluster,
                                    &lba);
    return result < 0 ? result : fat_read_sector(fs, lba, it->sector);
}

static int fat_iter_init(const fat32_info_t *fs, fat32_iter_t *it,
                         uint32_t cluster)
{
    memset(it, 0, sizeof(*it));
    if (!fat_cluster_valid(fs, cluster)) return OS_ERR_BAD_FORMAT;
    it->sector = kmalloc(fs->sector_size);
    if (!it->sector) return OS_ERR_NO_MEMORY;
    it->cluster = it->hare = cluster;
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
    if (it->slot % (fs->sector_size / 32U)) return 0;
    it->sector_in_cluster++;
    if (it->sector_in_cluster < fs->sectors_per_cluster)
        return fat_iter_load(fs, it);
    it->sector_in_cluster = 0;
    if (++it->cluster_steps > fs->cluster_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t next;
    int result = fat_next(fs, it->cluster, it->sector, &next);
    if (result < 0) return result;
    if (!next) { it->ended = true; return 0; }
    it->cluster = next;
    /* Floyd detection bounds a corrupt short cycle without reading the
     * entire FAT or allocating one bit per cluster. */
    for (unsigned step = 0; step < 2 && it->hare; step++) {
        result = fat_next(fs, it->hare, it->sector, &it->hare);
        if (result < 0) return result;
    }
    if (it->hare && it->hare == it->cluster) return OS_ERR_BAD_FORMAT;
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
    if (cp < 0x80) { bytes[0] = cp; count = 1; }
    else if (cp < 0x800) {
        bytes[0] = 0xc0 | (cp >> 6);
        bytes[1] = 0x80 | (cp & 0x3f);
        count = 2;
    } else if (cp < 0x10000) {
        if (cp >= 0xd800 && cp <= 0xdfff) return OS_ERR_INVALID_ENCODING;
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
    } else return OS_ERR_INVALID_ENCODING;
    if (*used + count > MAX_NAME) return OS_ERR_NAME_TOO_LONG;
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
        if (unit == 0) { ended = true; continue; }
        if (unit == 0xffff) {
            if (!ended) return OS_ERR_BAD_FORMAT;
            continue;
        }
        if (ended) return OS_ERR_BAD_FORMAT;
        uint32_t cp = unit;
        if (unit >= 0xd800 && unit <= 0xdbff) {
            if (++i >= units) return OS_ERR_INVALID_ENCODING;
            uint16_t low = it->lfn[i];
            if (low < 0xdc00 || low > 0xdfff)
                return OS_ERR_INVALID_ENCODING;
            cp = 0x10000U + (((uint32_t)unit - 0xd800U) << 10) +
                 (low - 0xdc00U);
        } else if (unit >= 0xdc00 && unit <= 0xdfff)
            return OS_ERR_INVALID_ENCODING;
        if (cp == '/' || cp == '\\') return OS_ERR_BAD_FORMAT;
        int result = fat_append_utf8(name, &used, cp);
        if (result < 0) return result;
    }
    if (!used) return OS_ERR_BAD_FORMAT;
    name[used] = 0;
    return 0;
}

static int fat_sfn_name(const uint8_t *de, char *name)
{
    size_t used = 0;
    for (unsigned section = 0; section < 2; section++) {
        unsigned begin = section ? 8 : 0, end = section ? 11 : 8;
        while (end > begin && de[end - 1] == ' ') end--;
        if (section && end > begin) name[used++] = '.';
        for (unsigned i = begin; i < end; i++) {
            uint8_t c = de[i];
            if (c < 0x20 || c >= 0x80 || c == '/' || c == '\\')
                return OS_ERR_INVALID_ENCODING; /* OEM codepage is unknown. */
            if ((de[12] & (section ? 0x10 : 0x08)) && c >= 'A' && c <= 'Z')
                c += 'a' - 'A';
            name[used++] = c;
        }
    }
    if (!used) return OS_ERR_BAD_FORMAT;
    name[used] = 0;
    return 0;
}

static int fat_iter_next(const fat32_info_t *fs, fat32_iter_t *it,
                         fat32_entry_t *entry)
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
            if (ord == 0 || ord > FAT32_LFN_SLOTS || (de[0] & 0xa0) ||
                de[12] ||
                fat16(de + 26)) return OS_ERR_BAD_FORMAT;
            if (de[0] & 0x40) {
                if (it->lfn_count) return OS_ERR_BAD_FORMAT;
                it->lfn_count = it->lfn_expected = ord;
                it->lfn_checksum = de[13];
            }
            if (!it->lfn_count || ord != it->lfn_expected ||
                de[13] != it->lfn_checksum) return OS_ERR_BAD_FORMAT;
            static const uint8_t offsets[13] = {
                1,3,5,7,9,14,16,18,20,22,24,28,30
            };
            for (unsigned i = 0; i < 13; i++)
                it->lfn[(ord - 1) * 13U + i] = fat16(de + offsets[i]);
            it->lfn_expected--;
        } else {
            if (it->lfn_count && (it->lfn_expected ||
                fat_sfn_checksum(de) != it->lfn_checksum))
                return OS_ERR_BAD_FORMAT;
            bool visible = !(de[11] & FAT32_ATTR_VOLUME);
            bool dot_entry = false;
            if (visible) {
                int result = it->lfn_count ?
                    fat_lfn_name(it, entry->name) :
                    fat_sfn_name(de, entry->name);
                if (result < 0) return result;
                dot_entry = !strcmp(entry->name, ".") ||
                            !strcmp(entry->name, "..");
                entry->first_cluster =
                    ((uint32_t)fat16(de + 20) << 16) | fat16(de + 26);
                entry->size = fat32(de + 28);
                entry->attrs = de[11];
                entry->ino = slot_ino;
                if (!dot_entry && (entry->attrs & FAT32_ATTR_DIR) &&
                    !fat_cluster_valid(fs, entry->first_cluster))
                    return OS_ERR_BAD_FORMAT;
                if (!dot_entry && !(entry->attrs & FAT32_ATTR_DIR) &&
                    entry->size &&
                    !fat_cluster_valid(fs, entry->first_cluster))
                    return OS_ERR_BAD_FORMAT;
                if (!dot_entry && !(entry->attrs & FAT32_ATTR_DIR) &&
                    (uint64_t)entry->size >
                        (uint64_t)fs->cluster_count * fs->cluster_bytes)
                    return OS_ERR_BAD_FORMAT;
            }
            it->lfn_count = it->lfn_expected = 0;
            int advance = fat_iter_advance(fs, it);
            if (advance < 0) return advance;
            if (visible && !dot_entry) return 1;
            continue;
        }
        int advance = fat_iter_advance(fs, it);
        if (advance < 0) return advance;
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
    return &fat_inode_cache[(((uintptr_t)sb >> 4) ^ ino) &
                            (FAT_INODE_BUCKETS - 1)];
}

static inode_t *fat_inode_find(super_block_t *sb, uint64_t ino)
{
    list_head_t *pos;
    list_for_each(pos, fat_inode_bucket(sb, ino)) {
        inode_t *inode = container_of(pos, inode_t, lru_node);
        if (inode->sb == sb && inode->ino == ino) return inode;
    }
    return NULL;
}

static bool fat_inode_try_get(inode_t *inode)
{
    int refs = atomic_read(&inode->refcount);
    while (refs > 0) {
        if (refs == INT32_MAX) halt();
        int old = atomic_cmpxchg(&inode->refcount, refs, refs + 1);
        if (old == refs) return true;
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
            list_add_tail(&candidate->lru_node,
                          fat_inode_bucket(candidate->sb, candidate->ino));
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

static int fat_node_delete(inode_t *inode)
{
    mutex_lock(&fat_inode_cache_lock);
    list_del_init(&inode->lru_node);
    mutex_unlock(&fat_inode_cache_lock);
    kfree(inode->private_data);
    inode->private_data = NULL;
    return 0;
}

static int fat_lookup(inode_t *dir, dentry_t *dentry);
static ssize_t fat_read(file_t *file, char *buf, size_t len, int64_t *pos);
static int fat_readdir(file_t *file, struct dirent *out, unsigned count);
static int fat_cluster_at(const fat32_info_t *fs, uint32_t start,
                          uint32_t index, uint8_t *scratch,
                          uint32_t *cluster);
static int fat_open(UNUSED inode_t *inode, file_t *file)
{
    if (file->flags & O_TRUNC)
        return OS_ERR_READ_ONLY;
    if (!S_ISDIR(file->inode->mode)) return 0;
    if ((file->flags & O_ACCMODE) != O_RDONLY) return OS_ERR_READ_ONLY;
    fat32_iter_t *it = kmalloc(sizeof(*it));
    if (!it) return OS_ERR_NO_MEMORY;
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    int result = fat_iter_init(fs, it, node->first_cluster);
    if (result < 0) { kfree(it); return result; }
    file->private_data = it;
    return 0;
}

static int fat_release(UNUSED inode_t *inode, file_t *file)
{
    fat32_iter_t *it = file->private_data;
    if (it) {
        if (it->sector) kfree(it->sector);
        kfree(it);
        file->private_data = NULL;
    }
    return 0;
}

static ssize_t fat_write(file_t *file, const char *buf,
                         size_t len, int64_t *pos)
{
    if (!pos || *pos < 0 || !S_ISREG(file->inode->mode))
        return OS_ERR_INVALID;
    if (!len) return 0;
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    if ((uint64_t)*pos >= file->inode->size) return OS_ERR_NO_SPACE;
    if (len > file->inode->size - (uint64_t)*pos)
        len = file->inode->size - (uint64_t)*pos;
    uint8_t *sector = kmalloc(fs->sector_size);
    if (!sector) return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    size_t done = 0;
    int error = 0;
    while (done < len) {
        uint64_t offset = (uint64_t)*pos + done;
        uint32_t cluster;
        error = fat_cluster_at(fs, node->first_cluster,
                               offset / fs->cluster_bytes, sector, &cluster);
        if (error < 0) break;
        uint32_t within = offset % fs->cluster_bytes;
        uint64_t lba;
        error = fat_cluster_sector(fs, cluster, within / fs->sector_size,
                                   &lba);
        if (error < 0) break;
        uint32_t in_sector = within % fs->sector_size;
        size_t take = fs->sector_size - in_sector;
        if (take > len - done) take = len - done;
        if (in_sector || take != fs->sector_size) {
            error = fat_read_sector(fs, lba, sector);
            if (error < 0) break;
        }
        memcpy(sector + in_sector, buf + done, take);
        error = partition_write_fs(fs->device, lba, 1, sector);
        if (error < 0) break;
        done += take;
    }
    mutex_unlock(&fs->io_lock);
    kfree(sector);
    *pos += done;
    return done ? (ssize_t)done : error;
}

static int fat_setattr(UNUSED inode_t *inode, UNUSED iattr_t *attr)
{
    return OS_ERR_READ_ONLY;
}

static int fat_fsync(file_t *file)
{
    fat32_info_t *fs = file->inode->sb->private_data;
    return block_flush_disk(fs->device->type == BLOCK_PARTITION ?
                            ((partition_t *)fs->device)->parent : fs->device);
}

static inode_operations_t fat_iops = {
    .lookup = fat_lookup,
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

static inode_t *fat_make_inode(super_block_t *sb, uint64_t ino,
                               uint32_t cluster, uint32_t size, uint8_t attrs)
{
    inode_t *inode = kmalloc(sizeof(*inode));
    if (!inode) return NULL;
    fat32_node_t *node = kmalloc(sizeof(*node));
    if (!node) { kfree(inode); return NULL; }
    memset(inode, 0, sizeof(*inode));
    node->first_cluster = cluster;
    node->attrs = attrs;
    inode->ino = ino;
    inode->mode = (attrs & FAT32_ATTR_DIR) ? S_IFDIR | 0555 : S_IFREG | 0444;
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

static bool fat_name_equal(const char *a, const char *b)
{
    /* ASCII case-insensitivity is the common short-name path. Unicode
     * uppercase tables belong with the writable VFAT implementation. */
    while (*a && *b) {
        uint8_t x = *a++, y = *b++;
        if (x >= 'A' && x <= 'Z') x += 'a' - 'A';
        if (y >= 'A' && y <= 'Z') y += 'a' - 'A';
        if (x != y) return false;
    }
    return !*a && !*b;
}

static int fat_lookup(inode_t *dir, dentry_t *dentry)
{
    fat32_info_t *fs = dir->sb->private_data;
    fat32_node_t *node = dir->private_data;
    fat32_iter_t it;
    int result = fat_iter_init(fs, &it, node->first_cluster);
    if (result < 0) return result;
    fat32_entry_t found;
    while ((result = fat_iter_next(fs, &it, &found)) > 0) {
        if (!fat_name_equal(found.name, dentry->name)) continue;
        inode_t *child = fat_make_inode(dir->sb, found.ino,
                                        found.first_cluster, found.size,
                                        found.attrs);
        if (!child) { result = OS_ERR_NO_MEMORY; break; }
        dentry->inode = child;
        dentry->in_mnt = dir->sb;
        kfree(it.sector);
        return VFS_LOOKUP_FOUND;
    }
    kfree(it.sector);
    return result < 0 ? result : VFS_LOOKUP_MISSING;
}

static int fat_readdir(file_t *file, struct dirent *out, unsigned count)
{
    fat32_info_t *fs = file->inode->sb->private_data;
    fat32_node_t *node = file->inode->private_data;
    fat32_iter_t *it = file->private_data;
    if (!it) return OS_ERR_INVALID;
    fat32_entry_t found;
    if (file->pos != it->visible_index) {
        if (it->sector) kfree(it->sector);
        int result = fat_iter_init(fs, it, node->first_cluster);
        if (result < 0) return result;
        while (it->visible_index < file->pos) {
            result = fat_iter_next(fs, it, &found);
            if (result <= 0) return result < 0 ? result : OS_ERR_INVALID;
            it->visible_index++;
        }
    }
    if (it->pending) found = it->pending_entry;
    else {
        int result = fat_iter_next(fs, it, &found);
        if (result <= 0) return result;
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

static int fat_cluster_at(const fat32_info_t *fs, uint32_t start,
                          uint32_t index, uint8_t *scratch,
                          uint32_t *cluster)
{
    if (!fat_cluster_valid(fs, start) || index >= fs->cluster_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t current = start, hare = start;
    for (uint32_t i = 0; i < index; i++) {
        int result = fat_next(fs, current, scratch, &current);
        if (result < 0) return result;
        if (!current) return OS_ERR_BAD_FORMAT;
        for (unsigned j = 0; j < 2 && hare; j++) {
            result = fat_next(fs, hare, scratch, &hare);
            if (result < 0) return result;
        }
        if (hare && current == hare) return OS_ERR_BAD_FORMAT;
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
    if ((uint64_t)*pos >= file->inode->size || !len) return 0;
    if (len > file->inode->size - (uint64_t)*pos)
        len = file->inode->size - (uint64_t)*pos;
    uint8_t *scratch = kmalloc(fs->sector_size);
    if (!scratch) return OS_ERR_NO_MEMORY;
    mutex_lock(&fs->io_lock);
    size_t done = 0;
    uint32_t cluster_index = (uint64_t)*pos / fs->cluster_bytes;
    uint32_t cluster = 0, hare = 0;
    int error = fat_cluster_at(fs, node->first_cluster, cluster_index,
                               scratch, &cluster);
    if (error < 0) {
        mutex_unlock(&fs->io_lock);
        kfree(scratch);
        return error;
    }
    hare = cluster;
    while (done < len) {
        uint64_t offset = (uint64_t)*pos + done;
        uint32_t wanted = offset / fs->cluster_bytes;
        while (cluster_index < wanted) {
            error = fat_next(fs, cluster, scratch, &cluster);
            if (error < 0) break;
            if (!cluster) { error = OS_ERR_BAD_FORMAT; break; }
            cluster_index++;
            for (unsigned step = 0; step < 2 && hare; step++) {
                error = fat_next(fs, hare, scratch, &hare);
                if (error < 0) break;
            }
            if (error < 0) break;
            if (hare && cluster == hare) { error = OS_ERR_BAD_FORMAT; break; }
        }
        if (error < 0) break;
        uint32_t within = offset % fs->cluster_bytes;
        uint64_t lba;
        error = fat_cluster_sector(fs, cluster, within / fs->sector_size,
                                   &lba);
        if (error < 0) break;
        error = fat_read_sector(fs, lba, scratch);
        if (error < 0) break;
        size_t take = fs->sector_size - within % fs->sector_size;
        if (take > len - done) take = len - done;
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
    if (!sb || !sb->part) return NULL;
    block_device_t *dev = &sb->part->device;
    if (dev->block_size < 512 || dev->block_size > 4096 ||
        (dev->block_size & (dev->block_size - 1))) return NULL;
    uint8_t *boot = kmalloc(dev->block_size);
    if (!boot) { *error = OS_ERR_NO_MEMORY; return NULL; }
    *error = partition_read(dev, 0, 1, boot);
    if (*error < 0) { kfree(boot); return NULL; }
    uint32_t bps = fat16(boot + 11);
    uint32_t spc = boot[13], reserved = fat16(boot + 14);
    uint32_t fats = boot[16], total16 = fat16(boot + 19);
    uint32_t fat16size = fat16(boot + 22);
    uint32_t total = total16 ? total16 : fat32(boot + 32);
    uint32_t fat_sectors = fat32(boot + 36);
    uint32_t root = fat32(boot + 44);
    uint32_t active = (fat16(boot + 40) & 0x80) ?
                      (fat16(boot + 40) & 0x0f) : 0;
    *error = OS_ERR_BAD_FORMAT;
    if (boot[510] != 0x55 || boot[511] != 0xaa ||
        bps != dev->block_size || !spc || spc > 128 || (spc & (spc - 1)) ||
        !reserved || !fats || fats > 2 || active >= fats ||
        fat16(boot + 17) || fat16size || !fat_sectors ||
        fat16(boot + 42) || !total || total > dev->total_blocks ||
        total <= reserved + (uint64_t)fats * fat_sectors) {
        kfree(boot);
        return NULL;
    }
    fat32_info_t *fs = kmalloc(sizeof(*fs));
    if (!fs) { *error = OS_ERR_NO_MEMORY; kfree(boot); return NULL; }
    fs->device = dev;
    fs->sector_size = bps;
    fs->sectors_per_cluster = spc;
    fs->cluster_bytes = bps * spc;
    fs->fat_sectors = fat_sectors;
    fs->fat_start = reserved + active * fat_sectors;
    fs->data_start = reserved + fats * fat_sectors;
    fs->cluster_count = (total - fs->data_start) / spc;
    fs->root_cluster = root;
    mutex_init(&fs->io_lock);
    kfree(boot);
    if (fs->cluster_count < 65525 || fs->cluster_count > 0x0fffffeeU ||
        (uint64_t)(fs->cluster_count + 2) * 4 >
        (uint64_t)fat_sectors * bps || !fat_cluster_valid(fs, root)) {
        kfree(fs);
        return NULL;
    }
    sb->private_data = fs;
    inode_t *inode = fat_make_inode(sb, 1, root, 0, FAT32_ATTR_DIR);
    if (!inode) { *error = OS_ERR_NO_MEMORY; sb->private_data = NULL; kfree(fs); }
    else *error = 0;
    return inode;
}

static void fat_put_super(super_block_t *sb)
{
    if (sb->private_data)
        kfree(sb->private_data);
    sb->private_data = NULL;
}

static int fat_sync(UNUSED super_block_t *sb)
{
    return 0;
}

super_operations_t fat32_super_ops = {
    .read_root_inode = fat_root,
    .sync_fs = fat_sync,
    .put_super = fat_put_super,
};
