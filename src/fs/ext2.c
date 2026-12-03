#include "fs/fs.h"
#include "fs/ext2.h"
#include "fs/file_cache.h"
#include "uutf8.h"
#include "fs/fsmod.h"
#include "mm/mm.h"
#include "const.h"
#include "lib/string.h"
#include "view/view.h"
#include "lib/timer.h"
#include "lib/klog.h"

#define NOATIME
#define EXT2_READ_WINDOW_BYTES (32U * 1024U)
#define EXT2_READ_WINDOW_BLOCKS (EXT2_READ_WINDOW_BYTES / EXT2_DEFAULT_BLOCK_SIZE)
#define EXT2_EXT_TIME_MAX (INT32_MAX + 3LL * (1LL << 32))

_Static_assert(sizeof(ext2_super_block_t) == 1024, "ext superblock layout");
_Static_assert(sizeof(ext2_inode_t) == 160, "ext inode extension layout");

/* ext4's extra timestamp stores an epoch in bits 0-1 and nanoseconds above
 * it. The old 32-bit field is signed even on 64-bit machines. */
int64_t ext2_decode_timestamp(uint32_t seconds, uint32_t extra)
{
    int64_t low = seconds;
    if (seconds & 0x80000000U)
        low -= 1LL << 32;
    return low + ((int64_t)(extra & 3U) << 32);
}

int ext2_encode_timestamp(int64_t seconds, bool extended,
                          uint32_t *low, uint32_t *extra)
{
    if (!low || !extra)
        return OS_ERR_INVALID;
    if ((!extended && (seconds < INT32_MIN || seconds > INT32_MAX)) ||
        (extended && (seconds < INT32_MIN || seconds > EXT2_EXT_TIME_MAX)))
        return OS_ERR_INVALID;
    uint32_t value = (uint32_t)seconds;
    int64_t signed_low = value;
    if (value & 0x80000000U)
        signed_low -= 1LL << 32;
    int64_t epoch = (seconds - signed_low) / (1LL << 32);
    if (epoch < 0 || epoch > 3)
        return OS_ERR_INVALID;
    *low = value;
    *extra = (uint32_t)epoch;
    return 0;
}

#define EXT2_TOUCH_ATIME 1U
#define EXT2_TOUCH_CTIME 2U
#define EXT2_TOUCH_MTIME 4U

static void ext2_touch(ext2_inode_t *ei, unsigned fields)
{
    uint32_t low, extra;
    /* Mount admission ensures the current clock is representable. */
    bool extended = ei->i_extra_isize >= 16;
    if (ext2_encode_timestamp((int64_t)get_time(), extended,
                              &low, &extra) < 0)
        return;
    if (fields & EXT2_TOUCH_ATIME) {
        ei->i_atime = low;
        ei->i_atime_extra = extra;
    }
    if (fields & EXT2_TOUCH_CTIME) {
        ei->i_ctime = low;
        ei->i_ctime_extra = extra;
    }
    if (fields & EXT2_TOUCH_MTIME) {
        ei->i_mtime = low;
        ei->i_mtime_extra = extra;
    }
}

static void ext2_init_new_inode(super_block_t *sb, ext2_inode_t *ei)
{
    ext2_fs_info_t *fsi = sb->private_data;
    if (fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE)
        ei->i_extra_isize = fsi->es.s_want_extra_isize;
    ext2_touch(ei, EXT2_TOUCH_ATIME | EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
}

static int ext2_create(struct inode *dir, struct dentry *dentry, int mode);
static int ext2_delete(struct inode *dir);
static int ext2_lookup(struct inode *dir, struct dentry *dentry);
static int ext2_mkdir(struct inode *dir, struct dentry *dentry, int mode);
static int ext2_rmdir(struct inode *dir, struct dentry *dentry);
static int ext2_setattr(struct inode *inode, struct iattr *attr);
static int ext2_unlink(struct inode *dir, struct dentry *dentry);
static int ext2_link(struct inode *dir, struct inode *target, const char *name);
static int ext2_symlink(struct inode *dir, struct dentry *dentry, const char *target);
static int ext2_mknod(struct inode *dir, struct dentry *dentry, int mode,
                      uint32_t rdev);
static ssize_t ext2_readlink(struct inode *inode, char *buf, size_t size);
static int ext2_rename(struct inode *old_dir, struct dentry *old_dentry,struct inode *new_dir, const char *new_name);

static ssize_t ext2_read(struct file *file, char *buf, size_t len, loff_t *ppos);
static ssize_t ext2_write(struct file *file, const char __user *buf, size_t len, loff_t *ppos);
static int ext2_open(UNUSED struct inode *inode,UNUSED struct file *file);
static int ext2_readdir(struct file *file, struct dirent *dirp, unsigned int count);
static int ext2_release(UNUSED struct inode *inode, UNUSED struct file *file);
static int ext2_fsync(UNUSED struct file *file);

static inode_t *ext2_read_root_inode(struct super_block *sb, int *error);
static int ext2_write_super(struct super_block *sb);
static int ext2_sync_fs(UNUSED struct super_block *sb);
static void ext2_put_super(struct super_block *sb);

/* tool functions */
static int ext2_set_block_all_zero(super_block_t *sb,uint32_t new_block,uint32_t block_size);
static int ext2_free_ind_blocks(struct super_block *sb, uint32_t block,
                               int level, ext2_inode_t *ei, int *freed);
static int ext2_count_ind_blocks(struct super_block *sb, uint32_t block,
                                int level, uint64_t *count);
static int ext2_shrink_to_direct(struct inode *inode, uint32_t new_size);
static int ext2_shrink_within_double(struct inode *inode, uint32_t new_size);
static int ext2_shrink_within_triple(struct inode *inode, uint32_t new_size);
static int ext2_bmap_alloc(struct inode *inode, uint32_t logical_block,
                           bool *dirty, bool *new_data);
static int ext2_write_inode(struct super_block *sb, uint32_t ino, struct ext2_inode *ei);
static inline uint16_t EXT2_DIR_REC_LEN(uint16_t name_len);
static int ext2_dir_add_entry(struct inode *dir, const char *name, uint32_t ino, uint8_t file_type);
static int ext2_dir_remove_entry(struct inode *dir, const char *name,
                                 uint32_t ino, uint8_t *removed_type);
static inode_t *ext2_iget(struct super_block *sb, uint32_t ino, int *error);
static int ext2_bmap(struct inode *inode, uint32_t logical_block);
static int ext2_bmap_range(struct inode *inode, uint32_t logical_block,
                           uint32_t count, uint32_t *blocks,
                           uint32_t *ind_buf, uint32_t *dind_buf);
static inode_t *ext2_create_VFS_inode(struct super_block *sb, struct ext2_inode *ei,uint64_t ino);
static int ext2_read_inode(struct super_block *sb, uint32_t ino, struct ext2_inode *ei);
static int ext2_rw_block(struct super_block *sb, uint32_t block_no, void *buf,bool read);
static int ext2_rw_super(struct super_block *sb, void *buf, bool read);
static int ext2_read_super(struct super_block *sb, struct ext2_super_block *es);
static int ext2_load_group_descs(struct super_block *sb);
static int ext2_alloc_block(struct super_block *sb);
static int ext2_free_block(struct super_block *sb, uint32_t block);
static int ext2_alloc_inode(struct super_block *sb);
static int ext2_free_inode(struct super_block *sb, uint32_t ino);

static struct inode_operations ext2_inode_ops = {
    .create = ext2_create,
    .delete = ext2_delete,
    .lookup = ext2_lookup,
    .mkdir = ext2_mkdir,
    .mknod = ext2_mknod,
    .rename = ext2_rename,
    .rmdir = ext2_rmdir,
    .setattr = ext2_setattr,
    .unlink = ext2_unlink,
    .link = ext2_link,
    .symlink = ext2_symlink,
    .readlink = ext2_readlink
};

static struct file_operations ext2_file_ops = {
    .read = ext2_read,
    .write = ext2_write,
    .open = ext2_open,
    .readdir = ext2_readdir,
    .release = ext2_release,
    .fsync = ext2_fsync
};

super_operations_t ext2_super_ops = {
    .read_root_inode = ext2_read_root_inode,
    .write_super = ext2_write_super,
    .sync_fs = ext2_sync_fs,
    .put_super = ext2_put_super,
};

#define EXT2_INODE_CACHE_BUCKETS 64
/* This index uses inode->lru_node and owns no inode reference. The last
 * inode_put removes the entry before ext2_delete releases the object;
 * get only succeeds from ref > 0. */
static mutex_t ext2_inode_cache_lock = {
    .wait_queue = LIST_HEAD_INIT(ext2_inode_cache_lock.wait_queue),
};
static list_head_t ext2_inode_cache[EXT2_INODE_CACHE_BUCKETS];
static bool ext2_inode_cache_ready;

static list_head_t *ext2_inode_bucket_locked(super_block_t *sb, uint64_t ino)
{
    if (!ext2_inode_cache_ready) {
        for (uint32_t i = 0; i < EXT2_INODE_CACHE_BUCKETS; i++)
            INIT_LIST_HEAD(&ext2_inode_cache[i]);
        ext2_inode_cache_ready = true;
    }
    return &ext2_inode_cache[(((uintptr_t)sb >> 4) ^ ino) &
                            (EXT2_INODE_CACHE_BUCKETS - 1)];
}

static inode_t *ext2_inode_find_locked(super_block_t *sb, uint64_t ino)
{
    list_head_t *bucket = ext2_inode_bucket_locked(sb, ino);
    list_head_t *pos;
    list_for_each(pos, bucket) {
        inode_t *inode = container_of(pos, inode_t, lru_node);
        if (inode->sb == sb && inode->ino == ino)
            return inode;
    }
    return NULL;
}

static bool ext2_inode_try_get(inode_t *inode)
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

static inode_t *ext2_inode_cached_get(super_block_t *sb, uint64_t ino)
{
    for (;;) {
        mutex_lock(&ext2_inode_cache_lock);
        inode_t *inode = ext2_inode_find_locked(sb, ino);
        if (!inode || ext2_inode_try_get(inode)) {
            mutex_unlock(&ext2_inode_cache_lock);
            return inode;
        }
        /* Last put has reached zero but has not removed the entry yet. */
        mutex_unlock(&ext2_inode_cache_lock);
        __asm__ __volatile__("pause");
    }
}

static inode_t *ext2_inode_cache_publish(inode_t *candidate)
{
    for (;;) {
        mutex_lock(&ext2_inode_cache_lock);
        inode_t *existing = ext2_inode_find_locked(candidate->sb, candidate->ino);
        if (!existing) {
            list_add_tail(&candidate->lru_node,
                          ext2_inode_bucket_locked(candidate->sb, candidate->ino));
            mutex_unlock(&ext2_inode_cache_lock);
            return candidate;
        }
        if (ext2_inode_try_get(existing)) {
            mutex_unlock(&ext2_inode_cache_lock);
            kfree(candidate->private_data);
            kfree(candidate);
            return existing;
        }
        mutex_unlock(&ext2_inode_cache_lock);
        __asm__ __volatile__("pause");
    }
}

static void ext2_inode_cache_remove(inode_t *inode)
{
    mutex_lock(&ext2_inode_cache_lock);
    list_del_init(&inode->lru_node);
    mutex_unlock(&ext2_inode_cache_lock);
}

static inode_t *ext2_read_root_inode(struct super_block *sb, int *error){
    *error = OS_ERR_INVALID;
    if (!sb || !sb->part)
        return NULL;
    struct ext2_inode ei;
    inode_t *inode;
    ext2_fs_info_t *info = kmalloc(sizeof(ext2_fs_info_t));
    if (!info) {
        *error = OS_ERR_NO_MEMORY;
        return NULL;
    }
    memset(info, 0, sizeof(*info));
    mutex_init(&info->free_count_lock);
    rwlock_init(&info->sync_gate);
    ext2_super_block_t *ext2sb = &info->es;
    bool loaded_groups = false;
    *error = ext2_read_super(sb,ext2sb);
    if (*error < 0)
        goto out_super_block;
    sb->private_data = info;
    info->block_size = 1024 << ext2sb->s_log_block_size;
    info->inode_size = EXT2_INODE_SIZE(ext2sb);
    *error = ext2_load_group_descs(sb);
    if (*error < 0) {
        klogf(KLOG_ERROR, "ext2", "%s: group descriptor load failed (%d)",
              sb->part->device.name, *error);
        goto out_super_block;
    }
    loaded_groups = true;
    *error = ext2_read_inode(sb,EXT2_ROOT_INO,&ei);
    if (*error < 0) {
        klogf(KLOG_ERROR, "ext2", "%s: root inode load failed (%d)",
              sb->part->device.name, *error);
        goto out_super_block;
    }
    inode = ext2_create_VFS_inode(sb,&ei,EXT2_ROOT_INO);
    if (!inode) {
        *error = OS_ERR_NO_MEMORY;
        goto out_super_block;
    }
    return inode;

out_super_block:
    if (loaded_groups) {
        for (uint32_t g = 0; g < info->group_count; g++) {
            kfree(info->group_descs[g].block_bitmap);
            kfree(info->group_descs[g].inode_bitmap);
        }
        kfree(info->group_descs);
    }
    sb->private_data = NULL;
    kfree(info);
    return NULL;
}

static int ext2_write_super(struct super_block *sb) {
    if (!sb || !sb->part || !sb->private_data)
        return OS_ERR_INVALID;
    return ext2_rw_super(sb, sb->private_data, false);
}

static int ext2_sync_fs(struct super_block *sb) {
    if (!sb || !sb->private_data)
        return OS_ERR_INVALID;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t descs_per_block = block_size / sizeof(struct ext2_group_desc);
    uint32_t first_desc_block = (block_size == 1024) ? 2 : 1;
    uint8_t *desc_block_buf = kmalloc(block_size);
    if (!desc_block_buf)
        return OS_ERR_NO_MEMORY;
    write_lock(&fsi->sync_gate);
    for (uint32_t first = 0; first < fsi->group_count; first += descs_per_block) {
        uint32_t block_idx = first_desc_block + first / descs_per_block;
        if (ext2_rw_block(sb, block_idx, desc_block_buf, true) < 0)
            goto out_error;
        uint32_t count = fsi->group_count - first;
        if (count > descs_per_block)
            count = descs_per_block;
        for (uint32_t i = 0; i < count; i++) {
            ext2_group_desc_cache_t *gd = &fsi->group_descs[first + i];
            struct ext2_group_desc *desc =
                (void *)(desc_block_buf + i * sizeof(*desc));
            desc->bg_free_blocks_count = gd->bg_free_blocks_count;
            desc->bg_free_inodes_count = gd->bg_free_inodes_count;
            desc->bg_used_dirs_count = gd->bg_used_dirs_count;
        }
        if (ext2_rw_block(sb, block_idx, desc_block_buf, false) < 0)
            goto out_error;
    }
    kfree(desc_block_buf);
    int ret = ext2_write_super(sb);
    write_unlock(&fsi->sync_gate);
    return ret;
out_error:
    write_unlock(&fsi->sync_gate);
    kfree(desc_block_buf);
    return OS_ERR_IO;
}

static void ext2_put_super(struct super_block *sb) {
    if (!sb || !sb->private_data)
        return;
    ext2_fs_info_t *fsi = sb->private_data;

    // 释放所有资源
    for (uint32_t g = 0; g < fsi->group_count; g++) {
        if (fsi->group_descs[g].block_bitmap)
            kfree(fsi->group_descs[g].block_bitmap);
        if (fsi->group_descs[g].inode_bitmap)
            kfree(fsi->group_descs[g].inode_bitmap);
    }
    kfree(fsi->group_descs);
    kfree(fsi);
}


static int ext2_create(struct inode *dir, struct dentry *dentry, int mode)
{
    struct super_block *sb = dir->sb;
    int allocated_ino;
    uint32_t ino;
    struct ext2_inode ei;
    inode_t *inode;

    // 分配inode号
    allocated_ino = ext2_alloc_inode(sb);
    if (allocated_ino < 0) return allocated_ino;
    ino = allocated_ino;

    // 初始化磁盘inode
    memset(&ei, 0, sizeof(ei));
    ei.i_mode = mode | S_IFREG; // mode应已包含S_IFREG，但确保
    ei.i_uid = 0; // 简化，可设为当前用户
    ei.i_gid = 0;
    ei.i_size = 0;
    ext2_init_new_inode(sb, &ei);
    ei.i_links_count = 1; // 新建文件链接数为1
    ei.i_blocks = 0; // 尚未分配块
    ei.i_flags = 0;
    // 清空块指针
    for (int i = 0; i < EXT2_N_BLOCKS; i++)
        ei.i_block[i] = 0;

    // 写回inode
    int written = ext2_write_inode(sb, ino, &ei);
    if (written < 0) {
        ext2_free_inode(sb, ino);
        return written;
    }

    // 先准备内存 inode；目录项公布后不能再因内存分配失败而丢失它。
    inode = ext2_create_VFS_inode(sb, &ei, ino);
    if (!inode) {
        ext2_free_inode(sb, ino);
        return OS_ERR_NO_MEMORY;
    }

    // 在父目录中添加目录项
    int added = ext2_dir_add_entry(dir, dentry->name, ino, EXT2_FT_REG_FILE);
    if (added < 0) {
        inode_put(inode);
        ext2_free_inode(sb, ino);
        return added;
    }

    // 关联到dentry
    dentry->inode = inode;

    // 父目录的inode也需要写回（修改时间变化）
    struct ext2_inode *dir_ei = (struct ext2_inode *)dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_MTIME);
    ext2_write_inode(sb, dir->ino, dir_ei);

    return 0;
}

static int ext2_delete(struct inode *inode)
{
    ext2_inode_cache_remove(inode);
    struct super_block *sb = inode->sb;
    ext2_inode_t *ei = inode->private_data;
    int ret = 0;

    if (atomic_read(&inode->link_count) == 0) {
        /* The VFS name is gone. Keep the disk inode allocated until it no
         * longer refers to blocks; a failed write leaves an orphan for fsck. */
        ei->i_links_count = 0;
        /* A fast symlink stores text in i_block, not block numbers. */
        if (!(S_ISLNK(inode->mode) && ei->i_blocks == 0) &&
            ext2_shrink_to_direct(inode, 0) < 0) {
            ret = -1;
        } else {
            ext2_inode_t cleared = {0};
            if (ext2_write_inode(sb, inode->ino, &cleared) < 0 ||
                ext2_free_inode(sb, inode->ino) < 0)
                ret = -1;
        }
    }

    kfree(ei);
    inode->private_data = NULL;
    return ret;
}

static int ext2_lookup(struct inode *dir, struct dentry *dentry)
{
    ext2_fs_info_t *fsi = dir->sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t blocks = (dir->size + block_size - 1) / block_size; // 目录占用的总块数
    size_t search_name_len = strlen(dentry->name);
    uint32_t block;
    uint8_t *buf = kmalloc(block_size);
    if (!buf) return OS_ERR_NO_MEMORY;

    #ifndef NOATIME
    ext2_inode_t *dir_ei = dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_ATIME);
    ext2_write_inode(dir->sb,dir->ino,dir_ei);
    #endif

    for (block = 0; block < blocks; block++) {
        uint32_t phys_block = ext2_bmap(dir, block);
        if ((int32_t)phys_block < 0) {
            kfree(buf);
            return (int32_t)phys_block;
        }
        if (phys_block == 0) {
            // 空洞块（目录不应该有空洞），跳过或视为空
            continue;
        }
        if (ext2_rw_block(dir->sb, phys_block, buf,true) < 0) {
            kfree(buf);
            return OS_ERR_IO;
        }

        uint32_t pos = 0;
        while (pos < block_size) {
            if (!ext2_dir_entry_valid(buf, block_size, pos)) {
                kfree(buf);
                return OS_ERR_BAD_FORMAT;
            }
            struct ext2_dir_entry_2 *de = (void *)(buf + pos);
            if (de->inode == 0) {
                // 已删除项，跳过
                pos += de->rec_len;
                continue;
            }

            int name_len = de->name_len;
            // 检查是否匹配（注意：ext2文件名不以'\0'结尾，需比较长度和内容）
            if (name_len == (int)search_name_len && !strncmp(de->name, dentry->name, name_len)) {
                // 找到
                int lookup_error = 0;
                inode_t *child_inode = ext2_iget(dir->sb, de->inode, &lookup_error);
                if (!child_inode) {
                    kfree(buf);
                    return lookup_error;
                }
                dentry->inode = child_inode;
                dentry->in_mnt = dir->sb;
                kfree(buf);
                return 0;
            }
            pos += de->rec_len;
        }
    }
    kfree(buf);
    return VFS_LOOKUP_MISSING;
}

static int ext2_mkdir(struct inode *dir, struct dentry *dentry, int mode)
{
    struct super_block *sb = dir->sb;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    int allocated_ino;
    uint32_t ino;
    struct ext2_inode ei;
    inode_t *new_inode;
    int ret = OS_ERR_UNCLASSIFIED;

    // 1. 分配 inode 号
    allocated_ino = ext2_alloc_inode(sb);
    if (allocated_ino < 0)
        return allocated_ino;
    ino = allocated_ino;

    // 2. 初始化磁盘 inode
    memset(&ei, 0, sizeof(ei));
    ei.i_mode = mode | S_IFDIR;
    ei.i_uid = 0;
    ei.i_gid = 0;
    ei.i_size = 0;
    ext2_init_new_inode(sb, &ei);
    ei.i_links_count = 2;               // "." + 父目录项
    ei.i_blocks = 0;
    ei.i_flags = 0;
    for (int i = 0; i < EXT2_N_BLOCKS; i++)
        ei.i_block[i] = 0;

    // 3. 创建内存 VFS inode（附带私有数据）
    new_inode = ext2_create_VFS_inode(sb, &ei, ino);
    if (!new_inode) {
        ret = OS_ERR_NO_MEMORY;
        goto out_inode;
    }

    // 4. 分配第一个数据块（逻辑块 0）
    uint32_t phys_block = ext2_bmap_alloc(new_inode, 0, NULL, NULL);
    if ((int32_t)phys_block < 0) {
        ret = (int32_t)phys_block;
        goto out_vfs_inode;
    }

    // 5. 初始化目录块
    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf) {
        ret = OS_ERR_NO_MEMORY;
        goto out_block_inode;
    }
    memset(block_buf, 0, block_size);

    // 计算目录项对齐长度（固定头部 8 字节）
    #define DIR_ENTRY_BASE 8
    uint16_t rec_len_self = (DIR_ENTRY_BASE + 1 + 3) & ~3;   // "."
    uint16_t rec_len_dotdot = block_size - rec_len_self;     // 剩余全部给 ".."

    // 写入 "."
    struct ext2_dir_entry_2 *de = (struct ext2_dir_entry_2 *)block_buf;
    de->inode = ino;
    de->rec_len = rec_len_self;
    de->name_len = 1;
    de->file_type = EXT2_FT_DIR;
    de->name[0] = '.';

    // 写入 ".."
    struct ext2_dir_entry_2 *de2 = (struct ext2_dir_entry_2 *)(block_buf + rec_len_self);
    de2->inode = dir->ino;
    de2->rec_len = rec_len_dotdot;
    de2->name_len = 2;
    de2->file_type = EXT2_FT_DIR;
    de2->name[0] = '.';
    de2->name[1] = '.';

    if (ext2_rw_block(sb, phys_block, block_buf,false) < 0) {
        kfree(block_buf);
        ret = OS_ERR_IO;
        goto out_block_inode;
    }
    kfree(block_buf);

    // 6. 更新新目录的 inode 信息
    new_inode->size = block_size;
    struct ext2_inode *new_ei = (struct ext2_inode *)new_inode->private_data;
    new_ei->i_size = block_size;
    new_ei->i_blocks = block_size / 512;   // 一个块（512 字节扇区计数）
    if (ext2_write_inode(sb, ino, new_ei) < 0) {
        ret = OS_ERR_IO;
        goto out_block_inode;
    }

    // 7. 在父目录中添加目录项
    ret = ext2_dir_add_entry(dir, dentry->name, ino, EXT2_FT_DIR);
    if (ret < 0)
        goto out_block_inode;

    // 8. 更新父目录的元数据
    struct ext2_inode *dir_ei = (struct ext2_inode *)dir->private_data;
    uint32_t old_mtime = dir_ei->i_mtime;
    uint32_t old_ctime = dir_ei->i_ctime;
    uint32_t old_mtime_extra = dir_ei->i_mtime_extra;
    uint32_t old_ctime_extra = dir_ei->i_ctime_extra;
    uint16_t old_links = dir_ei->i_links_count;
    ext2_touch(dir_ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    dir_ei->i_links_count++;        // 父目录增加一个子目录，链接计数加 1
    if (ext2_write_inode(sb, dir->ino, dir_ei) < 0) {
        if (ext2_dir_remove_entry(dir, dentry->name, ino, NULL) == 0) {
            dir_ei->i_mtime = old_mtime;
            dir_ei->i_ctime = old_ctime;
            dir_ei->i_mtime_extra = old_mtime_extra;
            dir_ei->i_ctime_extra = old_ctime_extra;
            dir_ei->i_links_count = old_links;
            ret = OS_ERR_IO;
            goto out_block_inode;
        }
        /* The directory entry could not be rolled back. Keep the VFS name
         * and inode, and retry the parent link count for a transient error. */
        (void)ext2_write_inode(sb, dir->ino, dir_ei);
    }

    // 9. 关联 dentry(ref count 初始化为1了)
    dentry->inode = new_inode;

    uint32_t group = (ino - 1) / fsi->es.s_inodes_per_group;
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];
    gd->bg_used_dirs_count++;

    return 0;
out_block_inode:
    ext2_free_block(sb, phys_block);
out_vfs_inode:
    // VFS link_count 仍为 1；delete 只释放 private_data，不会再次回收磁盘块。
    inode_put(new_inode);
out_inode:
    ext2_free_inode(sb, ino);
    return ret;
}

static int ext2_mknod(struct inode *dir, struct dentry *dentry, int mode,
                      UNUSED uint32_t rdev)
{
    if (!dir || !dentry || (mode & S_IFMT) != S_IFIFO)
        return OS_ERR_UNSUPPORTED;

    struct super_block *sb = dir->sb;
    int allocated_ino = ext2_alloc_inode(sb);
    if (allocated_ino < 0)
        return allocated_ino;
    uint32_t ino = (uint32_t)allocated_ino;

    struct ext2_inode ei;
    memset(&ei, 0, sizeof(ei));
    ei.i_mode = S_IFIFO | (mode & 07777);
    ei.i_uid = 0;
    ei.i_gid = 0;
    ei.i_size = 0;
    ext2_init_new_inode(sb, &ei);
    ei.i_links_count = 1;
    ei.i_blocks = 0;
    if (ext2_write_inode(sb, ino, &ei) < 0) {
        ext2_free_inode(sb, ino);
        return OS_ERR_IO;
    }

    inode_t *inode = ext2_create_VFS_inode(sb, &ei, ino);
    if (!inode) {
        ext2_free_inode(sb, ino);
        return OS_ERR_NO_MEMORY;
    }

    int added = ext2_dir_add_entry(dir, dentry->name, ino, EXT2_FT_FIFO);
    if (added < 0) {
        inode_put(inode);
        ext2_free_inode(sb, ino);
        return added;
    }
    dentry->inode = inode;

    struct ext2_inode *dir_ei = dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    (void)ext2_write_inode(sb, dir->ino, dir_ei);
    return 0;
}

static int ext2_symlink(struct inode *dir, struct dentry *dentry,
                        const char *target)
{
    if (!dir || !dentry || !target || !target[0])
        return OS_ERR_INVALID;
    size_t length = strlen(target);
    if (strlen(dentry->name) > MAX_NAME)
        return OS_ERR_TOO_LARGE;

    struct super_block *sb = dir->sb;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    if (length > (size_t)EXT2_NDIR_BLOCKS * block_size)
        return OS_ERR_TOO_LARGE;
    int allocated_ino = ext2_alloc_inode(sb);
    if (allocated_ino < 0)
        return allocated_ino;
    uint32_t ino = (uint32_t)allocated_ino;

    struct ext2_inode ei;
    memset(&ei, 0, sizeof(ei));
    ei.i_mode = S_IFLNK | 0777;
    ei.i_uid = 0;
    ei.i_gid = 0;
    ei.i_size = (uint32_t)length;
    ext2_init_new_inode(sb, &ei);
    ei.i_links_count = 1;
    ei.i_blocks = 0;
    if (length <= sizeof(ei.i_block)) {
        memcpy(ei.i_block, target, length);
    } else {
        uint8_t *block = kmalloc(block_size);
        if (!block) {
            ext2_free_inode(sb, ino);
            return OS_ERR_NO_MEMORY;
        }
        uint32_t count = (length + block_size - 1) / block_size;
        int failure = 0;
        for (uint32_t i = 0; i < count; i++) {
            int allocated = ext2_alloc_block(sb);
            if (allocated < 0) {
                failure = allocated;
                break;
            }
            ei.i_block[i] = (uint32_t)allocated;
            ei.i_blocks += block_size / 512;
            size_t offset = (size_t)i * block_size;
            size_t chunk = length - offset;
            if (chunk > block_size) chunk = block_size;
            memset(block, 0, block_size);
            memcpy(block, target + offset, chunk);
            if (ext2_rw_block(sb, ei.i_block[i], block, false) < 0) {
                failure = OS_ERR_IO;
                break;
            }
        }
        kfree(block);
        if (failure < 0) {
            for (uint32_t i = 0; i < count; i++)
                if (ei.i_block[i]) ext2_free_block(sb, ei.i_block[i]);
            ext2_free_inode(sb, ino);
            return failure;
        }
    }

    int written = ext2_write_inode(sb, ino, &ei);
    if (written < 0) {
        if (ei.i_blocks)
            for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++)
                if (ei.i_block[i]) ext2_free_block(sb, ei.i_block[i]);
        ext2_free_inode(sb, ino);
        return written;
    }

    inode_t *inode = ext2_create_VFS_inode(sb, &ei, ino);
    if (!inode) {
        if (ei.i_blocks)
            for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++)
                if (ei.i_block[i]) ext2_free_block(sb, ei.i_block[i]);
        ext2_free_inode(sb, ino);
        return OS_ERR_NO_MEMORY;
    }

    int added = ext2_dir_add_entry(dir, dentry->name, ino, EXT2_FT_SYMLINK);
    if (added < 0) {
        inode_put(inode);
        if (ei.i_blocks)
            for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++)
                if (ei.i_block[i]) ext2_free_block(sb, ei.i_block[i]);
        ext2_free_inode(sb, ino);
        return added;
    }
    dentry->inode = inode;

    struct ext2_inode *dir_ei = dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_MTIME);
    (void)ext2_write_inode(sb, dir->ino, dir_ei);
    return 0;
}

static ssize_t ext2_readlink(struct inode *inode, char *buf, size_t size)
{
    if (!inode || !buf || (inode->mode & S_IFMT) != S_IFLNK)
        return OS_ERR_INVALID;
    struct ext2_inode *ei = inode->private_data;
    if (!ei)
        return OS_ERR_BAD_FORMAT;
    size_t length = ei->i_size;
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    if (length > (size_t)EXT2_NDIR_BLOCKS * block_size ||
        (ei->i_blocks == 0 && length > sizeof(ei->i_block)))
        return OS_ERR_BAD_FORMAT;
    if (length > size)
        length = size;
    if (ei->i_blocks == 0) {
        memcpy(buf, ei->i_block, length);
    } else {
        uint8_t *block = kmalloc(block_size);
        if (!block) return OS_ERR_NO_MEMORY;
        for (size_t offset = 0; offset < length; offset += block_size) {
            uint32_t index = offset / block_size;
            if (!ei->i_block[index] ||
                ext2_rw_block(inode->sb, ei->i_block[index], block, true) < 0) {
                kfree(block);
                return OS_ERR_IO;
            }
            size_t chunk = length - offset;
            if (chunk > block_size) chunk = block_size;
            memcpy(buf + offset, block, chunk);
        }
        kfree(block);
    }
    return (ssize_t)length;
}

static int ext2_link(struct inode *dir, struct inode *target, const char *name)
{
    if (!dir || !target || !name || !name[0])
        return OS_ERR_INVALID;
    if (dir->sb != target->sb)
        return OS_ERR_CROSS_DEVICE;
    if (S_ISDIR(target->mode))
        return OS_ERR_NOT_PERMITTED;

    struct ext2_inode *ei = target->private_data;
    struct ext2_inode *dir_ei = dir->private_data;
    if (!ei || !dir_ei)
        return OS_ERR_BAD_FORMAT;
    if (ei->i_links_count >= UINT16_MAX)
        return OS_ERR_TOO_MANY_LINKS;

    uint8_t file_type = S_ISLNK(target->mode) ? EXT2_FT_SYMLINK :
                        EXT2_FT_REG_FILE;
    int ret = ext2_dir_add_entry(dir, name, target->ino, file_type);
    if (ret < 0)
        return ret;

    write_lock(&target->i_meta_lock);
    ei->i_links_count++;
    ext2_touch(ei, EXT2_TOUCH_CTIME);
    int written = ext2_write_inode(target->sb, target->ino, ei);
    if (written < 0) {
        ei->i_links_count--;
        write_unlock(&target->i_meta_lock);
        uint8_t removed_type;
        (void)ext2_dir_remove_entry(dir, name, target->ino, &removed_type);
        return written;
    }
    write_unlock(&target->i_meta_lock);

    ext2_touch(dir_ei, EXT2_TOUCH_MTIME);
    (void)ext2_write_inode(dir->sb, dir->ino, dir_ei);
    return 0;
}

static int ext2_unlink(struct inode *dir, struct dentry *dentry)
{
    struct super_block *sb = dir->sb;
    struct inode *inode = dentry->inode;
    struct ext2_inode *ei = (struct ext2_inode *)inode->private_data;
    uint32_t target_ino = inode->ino;

    if (S_ISDIR(inode->mode))
        return OS_ERR_IS_DIR;

    uint8_t removed_type;
    int removed = ext2_dir_remove_entry(dir, dentry->name, target_ino,
                                         &removed_type);
    if (removed < 0)
        return removed;

    /* An open file can be written while its name is removed. Serialize the
     * shared in-memory inode copy with vfs_write's i_meta_lock writer. */
    write_lock(&inode->i_meta_lock);
    ei->i_links_count--;
    int written = ext2_write_inode(sb, target_ino, ei);
    if (written < 0) {
        /* The name is already gone on disk. Restore it before telling VFS
         * that unlink failed, so its cached dentry still names a real file. */
        if (ext2_dir_add_entry(dir, dentry->name, target_ino,
                               removed_type) == 0) {
            ei->i_links_count++;
            write_unlock(&inode->i_meta_lock);
            return written;
        }
        /* The rollback also failed. The on-disk name is gone, so VFS must
         * drop its dentry; retry the inode count for a transient I/O error. */
        (void)ext2_write_inode(sb, target_ino, ei);
    }
    write_unlock(&inode->i_meta_lock);

    struct ext2_inode *dir_ei = (struct ext2_inode *)dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_MTIME);
    ext2_write_inode(sb, dir->ino, dir_ei);

    return 0;
}

/* The bytes beyond EOF in a retained block must be zero before size changes. */
static int ext2_zero_eof_tail(struct inode *inode, uint64_t size)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t offset = size % block_size;
    if (offset == 0)
        return 0;
    uint32_t phys_block = ext2_bmap(inode, size / block_size);
    if ((int32_t)phys_block < 0)
        return (int32_t)phys_block;
    if (phys_block == 0)
        return 0;

    uint8_t *buf = kmalloc(block_size);
    if (!buf)
        return OS_ERR_NO_MEMORY;
    if (ext2_rw_block(inode->sb, phys_block, buf, true) < 0) {
        kfree(buf);
        return OS_ERR_IO;
    }
    memset(buf + offset, 0, block_size - offset);
    int ret = ext2_rw_block(inode->sb, phys_block, buf, false);
    kfree(buf);
    return ret < 0 ? OS_ERR_IO : 0;
}

static int ext2_check_ind_tree(struct super_block *sb, uint32_t block, int level)
{
    if (!block)
        return 0;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t *buf = kmalloc(fsi->block_size);
    if (!buf)
        return OS_ERR_NO_MEMORY;
    if (ext2_rw_block(sb, block, buf, true) < 0) {
        kfree(buf);
        return OS_ERR_IO;
    }
    if (level > 1) {
        uint32_t per_block = fsi->block_size / sizeof(*buf);
        for (uint32_t i = 0; i < per_block; i++) {
            int checked = buf[i] ?
                          ext2_check_ind_tree(sb, buf[i], level - 1) : 0;
            if (checked < 0) {
                kfree(buf);
                return checked;
            }
        }
    }
    kfree(buf);
    return 0;
}

/* Persist the smaller inode before releasing blocks it no longer references. */
static int ext2_shrink_to_direct(struct inode *inode, uint32_t new_size)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    ext2_inode_t old = *ei;
    uint64_t old_size = inode->size;
    uint32_t new_blocks = ((uint64_t)new_size + fsi->block_size - 1) /
                          fsi->block_size;
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    uint32_t tail_block = 0;
    uint8_t *tail_backup = NULL;
    int failure = OS_ERR_UNCLASSIFIED;

    int checked = ext2_check_ind_tree(inode->sb,
                                      old.i_block[EXT2_IND_BLOCK], 1);
    if (checked < 0)
        return checked;
    checked = ext2_check_ind_tree(inode->sb,
                                 old.i_block[EXT2_DIND_BLOCK], 2);
    if (checked < 0)
        return checked;
    checked = ext2_check_ind_tree(inode->sb,
                                 old.i_block[EXT2_TIND_BLOCK], 3);
    if (checked < 0)
        return checked;

    if (new_size % fsi->block_size) {
        tail_block = ext2_bmap(inode, new_size / fsi->block_size);
        if ((int32_t)tail_block < 0)
            return (int32_t)tail_block;
        if (tail_block) {
            tail_backup = kmalloc(fsi->block_size);
            if (!tail_backup)
                return OS_ERR_NO_MEMORY;
            if (ext2_rw_block(inode->sb, tail_block, tail_backup, true) < 0) {
                kfree(tail_backup);
                return OS_ERR_IO;
            }
        }
    }
    int zeroed = ext2_zero_eof_tail(inode, new_size);
    if (zeroed < 0) {
        if (tail_backup)
            kfree(tail_backup);
        return zeroed;
    }

    for (uint32_t i = new_blocks; i < EXT2_NDIR_BLOCKS; i++) {
        if (ei->i_block[i])
            ei->i_block[i] = 0;
    }
    ei->i_block[EXT2_IND_BLOCK] = 0;
    ei->i_block[EXT2_DIND_BLOCK] = 0;
    ei->i_block[EXT2_TIND_BLOCK] = 0;
    ei->i_blocks = 0;
    for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++) {
        if (ei->i_block[i])
            ei->i_blocks += delta;
    }
    ei->i_size = new_size;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    int written = ext2_write_inode(inode->sb, inode->ino, ei);
    if (written < 0) {
        *ei = old;
        if (tail_backup)
            (void)ext2_rw_block(inode->sb, tail_block, tail_backup, false);
        if (tail_backup)
            kfree(tail_backup);
        return written;
    }

    inode->size = new_size;
    int freed = 0;
    for (uint32_t i = new_blocks; i < EXT2_NDIR_BLOCKS; i++) {
        if (!old.i_block[i])
            continue;
        failure = ext2_free_block(inode->sb, old.i_block[i]);
        if (failure < 0) {
            goto free_failed;
        }
        freed++;
    }
    ext2_inode_t release = old;
    if (old.i_block[EXT2_IND_BLOCK]) {
        failure = ext2_free_ind_blocks(inode->sb,
                                      old.i_block[EXT2_IND_BLOCK],
                                      1, &release, &freed);
        if (failure < 0) goto free_failed;
    }
    if (old.i_block[EXT2_DIND_BLOCK]) {
        failure = ext2_free_ind_blocks(inode->sb,
                                      old.i_block[EXT2_DIND_BLOCK],
                                      2, &release, &freed);
        if (failure < 0) goto free_failed;
    }
    if (old.i_block[EXT2_TIND_BLOCK]) {
        failure = ext2_free_ind_blocks(inode->sb,
                                      old.i_block[EXT2_TIND_BLOCK],
                                      3, &release, &freed);
        if (failure < 0) goto free_failed;
    }
    if (tail_backup)
        kfree(tail_backup);
    return 0;

free_failed:
    /* An old pointer can only be restored if none of its blocks is reusable. */
    if (!freed) {
        ext2_inode_t committed = *ei;
        *ei = old;
        if (ext2_write_inode(inode->sb, inode->ino, ei) == 0) {
            inode->size = old_size;
            if (tail_backup)
                (void)ext2_rw_block(inode->sb, tail_block,
                                    tail_backup, false);
        } else {
            *ei = committed;
        }
    }
    if (tail_backup)
        kfree(tail_backup);
    return failure;
}

static int ext2_shrink_to_indirect(struct inode *inode, uint32_t new_size)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    ext2_inode_t old = *ei;
    uint64_t old_size = inode->size;
    uint32_t block_size = fsi->block_size;
    uint32_t per_block = block_size / sizeof(uint32_t);
    uint32_t new_blocks = ((uint64_t)new_size + block_size - 1) / block_size;
    uint32_t ind_start = new_blocks - EXT2_NDIR_BLOCKS;
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    uint32_t *old_ind = NULL, *new_ind = NULL;
    uint8_t *tail_backup = NULL;
    uint32_t tail_block = 0;
    bool ind_changed = false;
    int freed = 0, ret = OS_ERR_UNCLASSIFIED;

    if (ind_start > per_block)
        return OS_ERR_TOO_LARGE;
    int checked = ext2_check_ind_tree(inode->sb,
                                      old.i_block[EXT2_DIND_BLOCK], 2);
    if (checked < 0)
        return checked;
    checked = ext2_check_ind_tree(inode->sb,
                                 old.i_block[EXT2_TIND_BLOCK], 3);
    if (checked < 0)
        return checked;
    if (old.i_block[EXT2_IND_BLOCK]) {
        old_ind = kmalloc(block_size);
        new_ind = kmalloc(block_size);
        if (!old_ind || !new_ind) {
            ret = OS_ERR_NO_MEMORY;
            goto out;
        }
        if (ext2_rw_block(inode->sb, old.i_block[EXT2_IND_BLOCK],
                          old_ind, true) < 0) {
            ret = OS_ERR_IO;
            goto out;
        }
        memcpy(new_ind, old_ind, block_size);
        for (uint32_t i = ind_start; i < per_block; i++) {
            if (new_ind[i]) {
                new_ind[i] = 0;
                ind_changed = true;
            }
        }
    }
    if (new_size % block_size) {
        tail_block = ext2_bmap(inode, new_size / block_size);
        if ((int32_t)tail_block < 0) {
            ret = (int32_t)tail_block;
            goto out;
        }
        if (tail_block) {
            tail_backup = kmalloc(block_size);
            if (!tail_backup) {
                ret = OS_ERR_NO_MEMORY;
                goto out;
            }
            if (ext2_rw_block(inode->sb, tail_block,
                              tail_backup, true) < 0) {
                ret = OS_ERR_IO;
                goto out;
            }
        }
    }
    ret = ext2_zero_eof_tail(inode, new_size);
    if (ret < 0)
        goto out;

    if (ind_changed &&
        ext2_rw_block(inode->sb, old.i_block[EXT2_IND_BLOCK],
                      new_ind, false) < 0) {
        ret = OS_ERR_IO;
        goto restore_tail;
    }

    ei->i_block[EXT2_DIND_BLOCK] = 0;
    ei->i_block[EXT2_TIND_BLOCK] = 0;
    ei->i_size = new_size;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    ei->i_blocks = 0;
    for (uint32_t i = 0; i < EXT2_NDIR_BLOCKS; i++) {
        if (ei->i_block[i])
            ei->i_blocks += delta;
    }
    if (old.i_block[EXT2_IND_BLOCK]) {
        ei->i_blocks += delta;
        for (uint32_t i = 0; i < ind_start; i++) {
            if (new_ind[i])
                ei->i_blocks += delta;
        }
    }
    ret = ext2_write_inode(inode->sb, inode->ino, ei);
    if (ret < 0) {
        *ei = old;
        if (ind_changed)
            (void)ext2_rw_block(inode->sb, old.i_block[EXT2_IND_BLOCK],
                                old_ind, false);
        goto restore_tail;
    }

    inode->size = new_size;
    if (old_ind) {
        for (uint32_t i = ind_start; i < per_block; i++) {
            if (old_ind[i]) {
                ret = ext2_free_block(inode->sb, old_ind[i]);
                if (ret < 0)
                    goto free_failed;
                freed++;
            }
        }
    }
    ext2_inode_t release = old;
    if (old.i_block[EXT2_DIND_BLOCK]) {
        ret = ext2_free_ind_blocks(inode->sb,
                                   old.i_block[EXT2_DIND_BLOCK],
                                   2, &release, &freed);
        if (ret < 0) goto free_failed;
    }
    if (old.i_block[EXT2_TIND_BLOCK]) {
        ret = ext2_free_ind_blocks(inode->sb,
                                   old.i_block[EXT2_TIND_BLOCK],
                                   3, &release, &freed);
        if (ret < 0) goto free_failed;
    }
    ret = 0;
    goto out;

free_failed:
    if (!freed) {
        ext2_inode_t committed = *ei;
        *ei = old;
        if (ext2_write_inode(inode->sb, inode->ino, ei) == 0) {
            inode->size = old_size;
            if (ind_changed)
                (void)ext2_rw_block(inode->sb, old.i_block[EXT2_IND_BLOCK],
                                    old_ind, false);
            goto restore_tail;
        }
        *ei = committed;
    }
    goto out;

restore_tail:
    if (tail_backup)
        (void)ext2_rw_block(inode->sb, tail_block, tail_backup, false);
out:
    if (tail_backup) kfree(tail_backup);
    if (new_ind) kfree(new_ind);
    if (old_ind) kfree(old_ind);
    return ret;
}

static int ext2_setattr(struct inode *inode, struct iattr *attr)
{
    if (!(attr->ia_valid & (ATTR_SIZE | ATTR_MODE | ATTR_ATIME | ATTR_MTIME)))
        return 0;

    ext2_fs_info_t *fsi = inode->sb->private_data;
    bool extended = fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE;
    uint32_t atime_low = 0, atime_extra = 0;
    uint32_t mtime_low = 0, mtime_extra = 0;
    /* Validate both timestamps before changing either field. */
    if (((attr->ia_valid & ATTR_ATIME) &&
         ext2_encode_timestamp(attr->ia_atime_sec, extended,
                               &atime_low, &atime_extra) < 0) ||
        ((attr->ia_valid & ATTR_MTIME) &&
         ext2_encode_timestamp(attr->ia_mtime_sec, extended,
                               &mtime_low, &mtime_extra) < 0))
        return OS_ERR_INVALID;

    ext2_inode_t *ei = inode->private_data;
    if (attr->ia_valid & ATTR_MODE) {
        uint32_t old_mode = inode->mode;
        uint32_t old_disk_mode = ei->i_mode;
        uint32_t old_ctime = ei->i_ctime;
        uint32_t old_ctime_extra = ei->i_ctime_extra;
        inode->mode = (inode->mode & S_IFMT) | (attr->ia_mode & 07777);
        ei->i_mode = inode->mode;
        ext2_touch(ei, EXT2_TOUCH_CTIME);
        int mode_ret = ext2_write_inode(inode->sb, inode->ino, ei);
        if (mode_ret < 0) {
            inode->mode = old_mode;
            ei->i_mode = old_disk_mode;
            ei->i_ctime = old_ctime;
            ei->i_ctime_extra = old_ctime_extra;
            return mode_ret;
        }
    }
    if (attr->ia_valid & (ATTR_ATIME | ATTR_MTIME)) {
        uint32_t old_atime = ei->i_atime;
        uint32_t old_mtime = ei->i_mtime;
        uint32_t old_ctime = ei->i_ctime;
        uint32_t old_atime_extra = ei->i_atime_extra;
        uint32_t old_mtime_extra = ei->i_mtime_extra;
        uint32_t old_ctime_extra = ei->i_ctime_extra;
        if (attr->ia_valid & ATTR_ATIME) {
            ei->i_atime = atime_low;
            ei->i_atime_extra = atime_extra;
        }
        if (attr->ia_valid & ATTR_MTIME) {
            ei->i_mtime = mtime_low;
            ei->i_mtime_extra = mtime_extra;
        }
        ext2_touch(ei, EXT2_TOUCH_CTIME);
        int time_ret = ext2_write_inode(inode->sb, inode->ino, ei);
        if (time_ret < 0) {
            ei->i_atime = old_atime;
            ei->i_mtime = old_mtime;
            ei->i_ctime = old_ctime;
            ei->i_atime_extra = old_atime_extra;
            ei->i_mtime_extra = old_mtime_extra;
            ei->i_ctime_extra = old_ctime_extra;
            return time_ret;
        }
    }
    if (!(attr->ia_valid & ATTR_SIZE))
        return 0;

    loff_t new_size = attr->ia_size;
    if (new_size < 0 || (uint64_t)new_size > UINT32_MAX)
        return OS_ERR_INVALID;
    uint64_t pointers_per_block = fsi->block_size / sizeof(uint32_t);
    uint64_t max_size = (EXT2_NDIR_BLOCKS + pointers_per_block +
                         pointers_per_block * pointers_per_block +
                         pointers_per_block * pointers_per_block *
                         pointers_per_block) * fsi->block_size;
    if ((uint64_t)new_size > max_size)
        return OS_ERR_TOO_LARGE;
    uint64_t old_size = inode->size;

    if ((uint64_t)new_size == old_size)
        return 0;

    if ((uint64_t)new_size < old_size &&
        ((uint64_t)new_size <= EXT2_NDIR_BLOCKS * fsi->block_size ||
         (!ei->i_block[EXT2_IND_BLOCK] &&
          !ei->i_block[EXT2_DIND_BLOCK] &&
          !ei->i_block[EXT2_TIND_BLOCK])))
        return ext2_shrink_to_direct(inode, new_size);
    if ((uint64_t)new_size < old_size &&
        (uint64_t)new_size <=
            (EXT2_NDIR_BLOCKS + pointers_per_block) * fsi->block_size)
        return ext2_shrink_to_indirect(inode, new_size);
    uint64_t triple_start = (EXT2_NDIR_BLOCKS + pointers_per_block +
                             pointers_per_block * pointers_per_block) *
                            fsi->block_size;
    if ((uint64_t)new_size < old_size &&
        (uint64_t)new_size > triple_start)
        return ext2_shrink_within_triple(inode, new_size);
    if ((uint64_t)new_size < old_size)
        return ext2_shrink_within_double(inode, new_size);

    int zeroed = ext2_zero_eof_tail(inode, old_size);
    if (zeroed < 0)
        return zeroed;

    uint32_t old_disk_size = ei->i_size;
    uint32_t old_mtime = ei->i_mtime;
    uint32_t old_ctime = ei->i_ctime;
    uint32_t old_mtime_extra = ei->i_mtime_extra;
    uint32_t old_ctime_extra = ei->i_ctime_extra;
    inode->size = new_size;

    // 更新磁盘 inode
    ei->i_size = new_size;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    int ret = ext2_write_inode(inode->sb, inode->ino, ei);
    if (ret < 0) {
        /* Growth did not change block ownership. Zeroing beyond the old EOF
         * is harmless while the old size remains visible. */
        inode->size = old_size;
        ei->i_size = old_disk_size;
        ei->i_mtime = old_mtime;
        ei->i_ctime = old_ctime;
        ei->i_mtime_extra = old_mtime_extra;
        ei->i_ctime_extra = old_ctime_extra;
    }
    return ret;
}

static int ext2_rmdir(struct inode *dir, struct dentry *dentry)
{
    struct super_block *sb = dir->sb;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    struct inode *inode = dentry->inode;
    struct ext2_inode *ei = (struct ext2_inode *)inode->private_data;
    uint32_t target_ino = inode->ino;
    uint32_t group = (target_ino - 1) / fsi->es.s_inodes_per_group;
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];

    if (!S_ISDIR(inode->mode)) return OS_ERR_NOT_DIR;
    /* VFS drops its sole directory name after success. A removable ext2
     * directory must have only '.' and its parent name left; otherwise an
     * extra on-disk link could still point at the inode we later reclaim. */
    if (ei->i_links_count != 2) return OS_ERR_BUSY;

    uint32_t blocks = (inode->size + block_size - 1) / block_size;
    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf) return OS_ERR_NO_MEMORY;

    int empty = 1;
    for (uint32_t blk = 0; blk < blocks; blk++) {
        uint32_t phys = ext2_bmap(inode, blk);
        if ((int32_t)phys < 0) {
            kfree(block_buf);
            return (int32_t)phys;
        }
        if (phys == 0) continue;   // 空洞
        if (ext2_rw_block(sb, phys, block_buf,true) < 0) {
            kfree(block_buf);
            return OS_ERR_IO;
        }
        uint32_t offset = 0;
        while (offset < block_size) {
            if (!ext2_dir_entry_valid(block_buf, block_size, offset)) {
                kfree(block_buf);
                return OS_ERR_BAD_FORMAT;
            }
            struct ext2_dir_entry_2 *de = (struct ext2_dir_entry_2 *)(block_buf + offset);
            if (de->inode != 0) {
                // 检查是否不是 . 或 ..
                if (de->name_len != 1 || de->name[0] != '.') {
                    if (de->name_len != 2 || de->name[0] != '.' || de->name[1] != '.') {
                        empty = 0;
                        break;
                    }
                }
            }
            offset += de->rec_len;
        }
        if (!empty) break;
    }

    kfree(block_buf);
    if (!empty) {
        return OS_ERR_NOT_EMPTY;
    }

    // 删除父目录中的目录项
    int removed = ext2_dir_remove_entry(dir, dentry->name, target_ino, NULL);
    if (removed < 0)
        return removed;

    // 更新目标 inode 的磁盘信息（i_links_count 减1）
    ei->i_links_count--;
    int written = ext2_write_inode(sb, target_ino, ei);
    if (written < 0) {
        /* A failed rmdir leaves the VFS dentry cached. Put the name back
         * before reporting failure to its caller. */
        if (ext2_dir_add_entry(dir, dentry->name, target_ino,
                               EXT2_FT_DIR) == 0) {
            ei->i_links_count++;
            return written;
        }
        /* Rollback failed too: the name is absent, so complete the VFS
         * removal and retry the target inode count for a transient error. */
        (void)ext2_write_inode(sb, target_ino, ei);
    }

    // 更新父目录的修改时间
    struct ext2_inode *dir_ei = (struct ext2_inode *)dir->private_data;
    ext2_touch(dir_ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    dir_ei->i_links_count -= 1;
    ext2_write_inode(sb, dir->ino, dir_ei);

    gd->bg_used_dirs_count--;

    return 0;
}

/* Validate the child's '..' before changing either parent's namespace. */
static int ext2_prepare_rename_dotdot(struct inode *child, struct inode *old_dir,
                                      uint8_t **buffer, uint32_t *phys_block,
                                      uint32_t *dotdot_offset)
{
    uint32_t block_size = ((ext2_fs_info_t *)child->sb->private_data)->block_size;
    uint32_t phys = ext2_bmap(child, 0);
    if (phys == 0 || (int32_t)phys < 0)
        return (int32_t)phys < 0 ? (int32_t)phys : OS_ERR_BAD_FORMAT;
    uint8_t *block = kmalloc(block_size);
    if (!block)
        return OS_ERR_NO_MEMORY;
    int error = OS_ERR_IO;
    if (ext2_rw_block(child->sb, phys, block, true) < 0)
        goto fail;
    error = OS_ERR_BAD_FORMAT;
    if (!ext2_dir_entry_valid(block, block_size, 0))
        goto fail;
    ext2_dir_entry_2_t *dot = (void *)block;
    uint32_t next = dot->rec_len;
    if (dot->inode != child->ino || dot->name_len != 1 ||
        dot->name[0] != '.' ||
        !ext2_dir_entry_valid(block, block_size, next))
        goto fail;
    ext2_dir_entry_2_t *dotdot = (void *)(block + next);
    if (dotdot->inode != old_dir->ino || dotdot->name_len != 2 ||
        dotdot->name[0] != '.' || dotdot->name[1] != '.')
        goto fail;
    *buffer = block;
    *phys_block = phys;
    *dotdot_offset = next;
    return 0;
fail:
    kfree(block);
    return error;
}

/* Open directory readers hold this inode's meta read lock. Keep parent
 * directory updates outside this lock to avoid a child-to-parent lock edge. */
static int ext2_write_rename_dotdot(struct inode *child, uint32_t phys_block,
                                    const uint8_t *buffer)
{
    write_lock(&child->i_meta_lock);
    int ret = ext2_rw_block(child->sb, phys_block, (void *)buffer, false);
    write_unlock(&child->i_meta_lock);
    return ret;
}

/* A failed rename rollback can leave two names for the same inode. */
static void ext2_rename_keep_extra_name(struct inode *inode)
{
    /* An open writer uses the same inode copy without the namespace lock. */
    write_lock(&inode->i_meta_lock);
    ext2_inode_t *ei = inode->private_data;
    if (ei->i_links_count < UINT16_MAX)
        ei->i_links_count++;
    if (atomic_read(&inode->link_count) < INT32_MAX)
        atomic_inc(&inode->link_count);
    (void)ext2_write_inode(inode->sb, inode->ino, ei);
    write_unlock(&inode->i_meta_lock);
}

static int ext2_rename(struct inode *old_dir, struct dentry *old_dentry,struct inode *new_dir, const char *new_name)
{
    struct super_block *sb = old_dir->sb;
    struct inode *inode = old_dentry->inode;
    struct ext2_inode *old_dir_ei = (struct ext2_inode *)old_dir->private_data;
    struct ext2_inode *new_dir_ei = (struct ext2_inode *)new_dir->private_data;
    uint32_t ino = inode->ino;
    uint8_t file_type = S_ISDIR(inode->mode) ? EXT2_FT_DIR : EXT2_FT_REG_FILE;
    uint8_t *dotdot_block = NULL;
    uint32_t dotdot_phys = 0, dotdot_offset = 0;
    int ret;

    if (old_dir == new_dir && strcmp(old_dentry->name, new_name) == 0)
        return 0;
    if (S_ISDIR(inode->mode) && old_dir != new_dir) {
        ret = ext2_prepare_rename_dotdot(inode, old_dir, &dotdot_block,
                                         &dotdot_phys, &dotdot_offset);
        if (ret < 0)
            return ret;
    }

    // 先添加目标项；添加失败时源项必须仍然存在。
    ret = ext2_dir_add_entry(new_dir, new_name, ino, file_type);
    if (ret < 0) {
        if (dotdot_block)
            kfree(dotdot_block);
        return ret;
    }

    ret = ext2_dir_remove_entry(old_dir, old_dentry->name, ino, NULL);
    if (ret < 0) {
        /* Prefer to undo the new name. If that also fails, a retry of the
         * source removal may still complete the requested rename. */
        if (ext2_dir_remove_entry(new_dir, new_name, ino, NULL) == 0) {
            if (dotdot_block)
                kfree(dotdot_block);
            return ret;
        }
        if (ext2_dir_remove_entry(old_dir, old_dentry->name, ino, NULL) < 0) {
            /* Both names may now reference this inode. Preserve their
             * lifetime even though rename must report the incomplete move. */
            ext2_rename_keep_extra_name(inode);
            if (dotdot_block)
                kfree(dotdot_block);
            return ret;
        }
    }

    /* Write '..' before changing either parent's link count. A failed block
     * write can then restore the two names without undoing parent metadata. */
    if (dotdot_block) {
        ext2_dir_entry_2_t *dotdot = (void *)(dotdot_block + dotdot_offset);
        dotdot->inode = new_dir->ino;
        ret = ext2_write_rename_dotdot(inode, dotdot_phys, dotdot_block);
        if (ret < 0) {
            dotdot->inode = old_dir->ino;
            if (ext2_dir_add_entry(old_dir, old_dentry->name, ino,
                                   file_type) == 0) {
                if (ext2_dir_remove_entry(new_dir, new_name, ino, NULL) == 0) {
                    kfree(dotdot_block);
                    return OS_ERR_IO;
                }
                /* Both names remain; '..' still points to the old parent. */
                ext2_rename_keep_extra_name(inode);
                kfree(dotdot_block);
                return OS_ERR_IO;
            }
            /* The old name could not be restored. Keep the new VFS name and
             * retry '..' for a transient write failure. */
            dotdot->inode = new_dir->ino;
            (void)ext2_write_rename_dotdot(inode, dotdot_phys, dotdot_block);
        }
        kfree(dotdot_block);
    }

    // 3. 如果是目录且跨目录移动，更新父目录的链接计数
    if (S_ISDIR(inode->mode) && old_dir != new_dir) {
        // old_dir 失去一个子目录，链接计数减1
        old_dir_ei->i_links_count--;
        // new_dir 增加一个子目录，链接计数加1
        new_dir_ei->i_links_count++;
    }

    // 4. 更新 old_dir 和 new_dir 的修改时间
    ext2_touch(new_dir_ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    ext2_touch(old_dir_ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    /* Names and '..' already describe the move. Retry a transient inode
     * table failure rather than reporting an error with the old VFS name. */
    if (ext2_write_inode(sb, old_dir->ino, old_dir_ei) < 0)
        (void)ext2_write_inode(sb, old_dir->ino, old_dir_ei);
    if (ext2_write_inode(sb, new_dir->ino, new_dir_ei) < 0)
        (void)ext2_write_inode(sb, new_dir->ino, new_dir_ei);

    return 0;
}


static ssize_t ext2_read_single(struct file *file, char *buf,
                                size_t len, loff_t *ppos)
{
    inode_t *inode = file->inode;
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    loff_t pos = *ppos;
    size_t count = len;
    ssize_t ret = 0;
    uint8_t *block_buf;

    #ifndef NOATIME
    ext2_inode_t *inode_ei = inode->private_data;
    ext2_touch(inode_ei, EXT2_TOUCH_ATIME);
    ext2_write_inode(inode->sb,inode->ino,inode_ei);
    #endif

    if (pos < 0)
        return OS_ERR_INVALID;
    if ((uint64_t)pos >= inode->size)
        return 0;
    if (count > inode->size - (uint64_t)pos)
        count = inode->size - (uint64_t)pos;

    while (count > 0) {
        uint32_t logical_block = pos / block_size;
        uint32_t offset = pos % block_size;
        uint32_t to_read = block_size - offset;
        if (to_read > count)
            to_read = count;

        uint32_t phys_block = ext2_bmap(inode, logical_block);
        if ((int32_t)phys_block < 0) {
            if (ret == 0)
                ret = (int32_t)phys_block;
            break;
        }

        block_buf = kmalloc(block_size);
        if (!block_buf) {
            if (ret == 0)
                ret = OS_ERR_NO_MEMORY;
            break;
        }

        if (phys_block == 0) {
            // 空洞块，用零填充
            memset(block_buf, 0, block_size);
        } else {
            if (ext2_rw_block(inode->sb, phys_block, block_buf,true) < 0) {
                kfree(block_buf);
                if (ret == 0)
                    ret = OS_ERR_IO;
                break;
            }
        }

        memcpy(buf, block_buf + offset, to_read);

        kfree(block_buf);

        buf += to_read;
        pos += to_read;
        count -= to_read;
        ret += to_read;
    }

    *ppos = pos;
    return ret;
}

/* Map one bounded read window before issuing any data I/O. Within the window,
 * adjacent physical blocks can share a partition read and an AHCI command. */
static ssize_t ext2_read(struct file *file, char *buf, size_t len,
                         loff_t *ppos)
{
    inode_t *inode = file->inode;
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    if (block_size < EXT2_DEFAULT_BLOCK_SIZE ||
        block_size > EXT2_READ_WINDOW_BYTES / 2 ||
        EXT2_READ_WINDOW_BYTES % block_size || len < block_size * 2)
        return ext2_read_single(file, buf, len, ppos);

    loff_t pos = *ppos;
    if (pos < 0) return OS_ERR_INVALID;
    if ((uint64_t)pos >= inode->size) return 0;
    size_t remaining = len;
    if (remaining > inode->size - (uint64_t)pos)
        remaining = inode->size - (uint64_t)pos;
    if (remaining < block_size * 2)
        return ext2_read_single(file, buf, len, ppos);
    block_device_t *dev = &inode->sb->part->device;
    if (!dev->read || !dev->block_size || block_size < dev->block_size ||
        block_size % dev->block_size)
        return ext2_read_single(file, buf, len, ppos);

    uint32_t first_offset = (uint32_t)(pos % block_size);
    size_t wanted = remaining + first_offset;
    if (wanted > EXT2_READ_WINDOW_BYTES) wanted = EXT2_READ_WINDOW_BYTES;
    uint32_t window_bytes = (uint32_t)((wanted + block_size - 1) /
                                       block_size) * block_size;
    uint32_t data_pages = (window_bytes + 4095) / 4096;
    uint64_t data_phy = alloc_n_pages_4k(data_pages);
    if (!data_phy) return ext2_read_single(file, buf, len, ppos);
    uint8_t *data = easy_phy2linear(data_phy);
    uint32_t *ind_buf = kmalloc(block_size);
    uint32_t *dind_buf = kmalloc(block_size);
    if (!ind_buf || !dind_buf) {
        if (ind_buf) kfree(ind_buf);
        if (dind_buf) kfree(dind_buf);
        free_n_pages_4k(data_pages, data_phy);
        return ext2_read_single(file, buf, len, ppos);
    }

#ifndef NOATIME
    ext2_inode_t *inode_ei = inode->private_data;
    ext2_touch(inode_ei, EXT2_TOUCH_ATIME);
    ext2_write_inode(inode->sb, inode->ino, inode_ei);
#endif

    uint32_t sectors_per_block = block_size / dev->block_size;
    ssize_t ret = 0;
    while (remaining) {
        uint32_t offset = (uint32_t)(pos % block_size);
        size_t take = remaining;
        if (take > window_bytes - offset)
            take = window_bytes - offset;
        uint32_t nblocks = (uint32_t)((offset + take + block_size - 1) /
                                       block_size);
        uint32_t blocks[EXT2_READ_WINDOW_BLOCKS];
        int mapped = ext2_bmap_range(inode, (uint32_t)(pos / block_size),
                                     nblocks, blocks, ind_buf, dind_buf);
        if (mapped < 0) {
            if (!ret) ret = mapped;
            break;
        }
        int io_error = 0;
        for (uint32_t i = 0; i < nblocks;) {
            uint32_t run = 1;
            if (!blocks[i]) {
                memset(data + i * block_size, 0, block_size);
            } else {
                while (i + run < nblocks && blocks[i + run] &&
                       blocks[i + run] == blocks[i + run - 1] + 1)
                    run++;
                io_error = dev->read(dev,
                                     (uint64_t)blocks[i] * sectors_per_block,
                                     run * sectors_per_block,
                                     data + i * block_size);
                if (io_error < 0) break;
            }
            i += run;
        }
        if (io_error < 0) {
            if (!ret) ret = OS_ERR_IO;
            break;
        }
        memcpy(buf, data + offset, take);
        pos += take;
        buf += take;
        remaining -= take;
        ret += take;
    }
    kfree(dind_buf);
    kfree(ind_buf);
    free_n_pages_4k(data_pages, data_phy);
    *ppos = pos;
    return ret;
}

/* A failed data write must not leave a newly allocated block reachable. */
static int ext2_rollback_new_data(inode_t *inode, uint32_t logical_block,
                                  uint32_t phys_block, uint8_t *scratch)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    uint32_t per_block = fsi->block_size / sizeof(uint32_t);
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    uint32_t *entries = (uint32_t *)scratch;
    uint32_t parent_block;
    uint32_t index;

    if (ei->i_blocks < delta)
        return OS_ERR_BAD_FORMAT;

    if (logical_block < EXT2_NDIR_BLOCKS) {
        if (ei->i_block[logical_block] != phys_block)
            return OS_ERR_BAD_FORMAT;
        ei->i_block[logical_block] = 0;
    } else if (logical_block < EXT2_NDIR_BLOCKS + per_block) {
        parent_block = ei->i_block[EXT2_IND_BLOCK];
        index = logical_block - EXT2_NDIR_BLOCKS;
        if (!parent_block)
            return OS_ERR_BAD_FORMAT;
        if (ext2_rw_block(inode->sb, parent_block, scratch, true) < 0)
            return OS_ERR_IO;
        if (entries[index] != phys_block)
            return OS_ERR_BAD_FORMAT;
        entries[index] = 0;
        if (ext2_rw_block(inode->sb, parent_block, scratch, false) < 0)
            return OS_ERR_IO;
    } else if ((uint64_t)logical_block < EXT2_NDIR_BLOCKS + per_block +
                                        (uint64_t)per_block * per_block) {
        uint32_t offset = logical_block - EXT2_NDIR_BLOCKS - per_block;
        if (!ei->i_block[EXT2_DIND_BLOCK])
            return OS_ERR_BAD_FORMAT;
        if (ext2_rw_block(inode->sb, ei->i_block[EXT2_DIND_BLOCK], scratch, true) < 0)
            return OS_ERR_IO;
        parent_block = entries[offset / per_block];
        index = offset % per_block;
        if (!parent_block)
            return OS_ERR_BAD_FORMAT;
        if (ext2_rw_block(inode->sb, parent_block, scratch, true) < 0)
            return OS_ERR_IO;
        if (entries[index] != phys_block)
            return OS_ERR_BAD_FORMAT;
        entries[index] = 0;
        if (ext2_rw_block(inode->sb, parent_block, scratch, false) < 0)
            return OS_ERR_IO;
    } else {
        uint64_t offset = (uint64_t)logical_block - EXT2_NDIR_BLOCKS -
                          per_block - (uint64_t)per_block * per_block;
        if (offset >= (uint64_t)per_block * per_block * per_block)
            return OS_ERR_TOO_LARGE;
        parent_block = ei->i_block[EXT2_TIND_BLOCK];
        if (!parent_block)
            return OS_ERR_BAD_FORMAT;
        uint32_t indices[3] = {
            offset / ((uint64_t)per_block * per_block),
            (offset / per_block) % per_block,
            offset % per_block
        };
        for (int level = 0; level < 2; level++) {
            if (ext2_rw_block(inode->sb, parent_block, scratch, true) < 0)
                return OS_ERR_IO;
            parent_block = entries[indices[level]];
            if (!parent_block)
                return OS_ERR_BAD_FORMAT;
        }
        if (ext2_rw_block(inode->sb, parent_block, scratch, true) < 0)
            return OS_ERR_IO;
        if (entries[indices[2]] != phys_block)
            return OS_ERR_BAD_FORMAT;
        entries[indices[2]] = 0;
        if (ext2_rw_block(inode->sb, parent_block, scratch, false) < 0)
            return OS_ERR_IO;
    }

    ei->i_blocks -= delta;
    return ext2_free_block(inode->sb, phys_block);
}

/* Undo a directory growth before its inode size and new mapping are published. */
static int ext2_rollback_dir_growth(inode_t *dir, uint32_t logical_block,
                                    uint32_t phys_block, uint32_t old_ind,
                                    uint32_t old_dind, uint32_t old_mid,
                                    uint8_t *scratch)
{
    ext2_fs_info_t *fsi = dir->sb->private_data;
    ext2_inode_t *ei = dir->private_data;
    uint32_t per_block = fsi->block_size / sizeof(uint32_t);
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    uint32_t *entries = (uint32_t *)scratch;

    if (phys_block) {
        int ret = ext2_rollback_new_data(dir, logical_block, phys_block, scratch);
        if (ret < 0)
            return ret;
    } else {
        int mapped = ext2_bmap(dir, logical_block);
        if (mapped < 0)
            return mapped;
        if (mapped != 0) {
            /* A failed allocation may have left a pointer; do not free its block. */
            return OS_ERR_BAD_FORMAT;
        }
    }

    if (logical_block < EXT2_NDIR_BLOCKS)
        return 0;
    if (logical_block < EXT2_NDIR_BLOCKS + per_block) {
        if (!old_ind && ei->i_block[EXT2_IND_BLOCK]) {
            if (ei->i_blocks < delta)
                return OS_ERR_BAD_FORMAT;
            uint32_t new_ind = ei->i_block[EXT2_IND_BLOCK];
            ei->i_block[EXT2_IND_BLOCK] = 0;
            ei->i_blocks -= delta;
            return ext2_free_block(dir->sb, new_ind);
        }
        return 0;
    }

    uint32_t index = (logical_block - EXT2_NDIR_BLOCKS - per_block) / per_block;
    uint32_t dind = ei->i_block[EXT2_DIND_BLOCK];
    if (!dind || (old_dind && old_mid))
        return 0;
    if (ext2_rw_block(dir->sb, dind, scratch, true) < 0)
        return OS_ERR_IO;
    uint32_t mid = entries[index];
    if (old_dind) {
        if (mid) {
            if (ei->i_blocks < delta)
                return OS_ERR_BAD_FORMAT;
            entries[index] = 0;
            if (ext2_rw_block(dir->sb, dind, scratch, false) < 0)
                return OS_ERR_IO;
            ei->i_blocks -= delta;
            return ext2_free_block(dir->sb, mid);
        }
    } else {
        if (ei->i_blocks < (mid ? 2U : 1U) * delta)
            return OS_ERR_BAD_FORMAT;
        ei->i_block[EXT2_DIND_BLOCK] = 0;
        if (mid) {
            ei->i_blocks -= delta;
            int ret = ext2_free_block(dir->sb, mid);
            if (ret < 0)
                return ret;
        }
        ei->i_blocks -= delta;
        return ext2_free_block(dir->sb, dind);
    }
    return 0;
}

static ssize_t ext2_write_direct(struct file *file, const char *buf,
                                 size_t len, loff_t *ppos)
{
    inode_t *inode = file->inode;
    /* Directory data and block pointers are owned by directory operations.
     * A file write reaches here with only the directory meta read lock. */
    if (!S_ISREG(inode->mode))
        return S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    loff_t pos = *ppos;
    size_t count = len;
    ssize_t ret = 0;
    uint8_t *block_buf;
    bool dirty = false;

    /* i_size and the logical block index are narrower than loff_t. Check
     * before casting the block number or touching any existing data block. */
    if (len && (pos < 0 || (uint64_t)pos > UINT32_MAX ||
                len > UINT32_MAX - (uint64_t)pos))
        return OS_ERR_TOO_LARGE;

    while (count > 0) {
        uint32_t logical_block = pos / block_size;
        uint32_t offset = pos % block_size;
        uint32_t to_write = block_size - offset;
        if (to_write > count)
            to_write = count;

        block_buf = kmalloc(block_size);
        if (!block_buf) {
            if (ret == 0)
                ret = OS_ERR_NO_MEMORY;
            break;
        }

        /* 获取或分配物理块 */
        bool new_data = false;
        uint32_t phys_block = ext2_bmap_alloc(inode, logical_block,
                                             &dirty, &new_data);
        if ((int32_t)phys_block < 0) {
            kfree(block_buf);
            if (ret == 0)
                ret = (int32_t)phys_block;
            break;
        }

        /* 如果写入不覆盖整个块，需要先读取原块 */
        if (to_write != block_size && !new_data) {
            if (ext2_rw_block(inode->sb, phys_block, block_buf,true) < 0) {
                kfree(block_buf);
                if (ret == 0)
                    ret = OS_ERR_IO;
                break;
            }
        } else if (new_data && to_write != block_size) {
            memset(block_buf, 0, block_size);
        }

        /* 复制用户数据到缓冲区（此处假设 buf 在内核空间，实际需用 copy_from_user） */
        memcpy(block_buf + offset, (void *)buf, to_write);

        /* 写回磁盘 */
        if (ext2_rw_block(inode->sb, phys_block, block_buf, false) < 0) {
            int rollback = 0;
            if (new_data)
                rollback = ext2_rollback_new_data(inode, logical_block,
                                                  phys_block, block_buf);
            kfree(block_buf);
            if (ret == 0)
                ret = rollback < 0 ? rollback : OS_ERR_IO;
            break;
        }

        kfree(block_buf);

        buf += to_write;
        pos += to_write;
        count -= to_write;
        ret += to_write;
    }

    int metadata_error = 0;
    if (ret > 0 || dirty) {
        /* 更新文件大小 */
        if (pos > (loff_t)inode->size) {
            inode->size = pos;
        }
        /* 更新 inode 的磁盘副本（包括大小、块指针等） */
        struct ext2_inode *ei = (struct ext2_inode *)inode->private_data;
        ei->i_size = inode->size;
        ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
        metadata_error = ext2_write_inode(inode->sb, inode->ino, ei);
    }

    if (ret > 0)
        *ppos = pos;
    return metadata_error < 0 ? metadata_error : ret;
}

int ext2_cached_page_writeback(inode_t *inode, uint64_t offset,
                               const void *data, size_t length)
{
    if (offset > UINT32_MAX || length > UINT32_MAX - offset)
        return OS_ERR_TOO_LARGE;
    file_t backing = {.inode = inode};
    loff_t position = (loff_t)offset;
    ssize_t written = ext2_write_direct(&backing, data, length, &position);
    return written == (ssize_t)length ? 0 :
           written < 0 ? (int)written : OS_ERR_IO;
}

static ssize_t ext2_write(struct file *file, const char *buf, size_t len,
                          loff_t *ppos)
{
    inode_t *inode = file->inode;
    if (!S_ISREG(inode->mode))
        return S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;
    loff_t pos = *ppos;
    if (len && (pos < 0 || (uint64_t)pos > UINT32_MAX ||
                len > UINT32_MAX - (uint64_t)pos))
        return OS_ERR_TOO_LARGE;
    if (!len) return 0;
    ssize_t accepted = file_cache_write(file, (uint64_t)pos, buf, len);
    if (accepted <= 0) return accepted;
    pos += accepted;
    if ((uint64_t)pos > inode->size) inode->size = (uint64_t)pos;
    struct ext2_inode *ei = inode->private_data;
    ei->i_size = inode->size;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    int error = ext2_write_inode(inode->sb, inode->ino, ei);
    *ppos = pos;
    return error < 0 ? error : accepted;
}

static int ext2_open(UNUSED struct inode *inode,UNUSED struct file *file){
    return 0;
}

static int ext2_readdir(struct file *file, struct dirent *dirp, unsigned int count)
{
    inode_t *inode = file->inode;
    ext2_fs_info_t *fsi = inode->sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t blocks = (inode->size + block_size - 1) / block_size;
    /* A physical byte offset survives removal of earlier entries. ext2
     * merges the removed record into its predecessor without shifting the
     * start of any later record. */
    uint64_t cursor = (uint64_t)file->pos;
    uint64_t first_block = cursor / block_size;
    if (first_block >= blocks) return 0;
    uint32_t block_idx;
    uint8_t *buf = kmalloc(block_size);
    if (!buf) return OS_ERR_NO_MEMORY;

    #ifndef NOATIME
    ext2_inode_t *inode_ei = inode->private_data;
    ext2_touch(inode_ei, EXT2_TOUCH_ATIME);
    ext2_write_inode(inode->sb,inode->ino,inode_ei);
    #endif

    for (block_idx = (uint32_t)first_block; block_idx < blocks; block_idx++) {
        uint32_t phys = ext2_bmap(inode, block_idx);
        if ((int32_t)phys < 0) {
            kfree(buf);
            return (int32_t)phys;
        }
        if (phys == 0) {
            // 空洞块，跳过（目录不应有空洞）
            continue;
        }
        if (ext2_rw_block(inode->sb, phys, buf,true) < 0) {
            kfree(buf);
            return OS_ERR_IO;
        }
        uint32_t offset = 0;
        while (offset < block_size) {
            if (!ext2_dir_entry_valid(buf, block_size, offset)) {
                kfree(buf);
                return OS_ERR_BAD_FORMAT;
            }
            struct ext2_dir_entry_2 *de = (struct ext2_dir_entry_2 *)(buf + offset);
            if (de->inode != 0) {
                uint64_t entry_start = (uint64_t)block_idx * block_size + offset;
                if (entry_start >= cursor) {
                    uint16_t name_len = de->name_len;
                    if (!name_len) {
                        kfree(buf);
                        return OS_ERR_BAD_FORMAT;
                    }
                    if (!os_utf8_valid(de->name, name_len)) {
                        kfree(buf);
                        return OS_ERR_INVALID_ENCODING;
                    }
                    uint16_t reclen = sizeof(struct dirent) + name_len + 1;
                    if (reclen > count) {
                        kfree(buf);
                        return OS_ERR_INVALID;
                    }
                
                    // 先写固定头部（d_ino, d_reclen, d_type）
                    struct dirent hdr = {0};
                    hdr.d_ino = de->inode;
                    hdr.d_reclen = reclen;
                    switch (de->file_type) {
                        case EXT2_FT_REG_FILE: hdr.d_type = DT_REG; break;
                        case EXT2_FT_DIR:      hdr.d_type = DT_DIR; break;
                        case EXT2_FT_CHRDEV:   hdr.d_type = DT_CHR; break;
                        case EXT2_FT_BLKDEV:   hdr.d_type = DT_BLK; break;
                        case EXT2_FT_FIFO:     hdr.d_type = DT_FIFO; break;
                        case EXT2_FT_SOCK:     hdr.d_type = DT_SOCK; break;
                        case EXT2_FT_SYMLINK:  hdr.d_type = DT_LNK; break;
                        default:                hdr.d_type = DT_UNKNOWN;
                    }
                    memcpy(dirp, &hdr, sizeof(struct dirent));
                
                    // 再写文件名（d_name 区域）
                    char *name_ptr = dirp->d_name;
                    memcpy(name_ptr, de->name, name_len);
                    name_ptr[name_len] = 0;
                
                    file->pos = entry_start + de->rec_len;
                    kfree(buf);
                    return reclen;
                
                }
            }
            offset += de->rec_len;
        }
    }
    kfree(buf);
    return 0;  // 无更多目录项
}

static int ext2_release(UNUSED struct inode *inode, UNUSED struct file *file){
    return 0;
}

static int ext2_fsync(UNUSED struct file *file){
    return 0;
}


static int ext2_set_block_all_zero(super_block_t *sb,uint32_t new_block,uint32_t block_size){
    char *temp = kmalloc(block_size);
    if (!temp)
        return OS_ERR_NO_MEMORY;
    memset(temp,0,block_size);
    int result = ext2_rw_block(sb,new_block,temp,false);
    kfree(temp);
    return result < 0 ? OS_ERR_IO : 0;
}

static int ext2_free_ind_blocks(struct super_block *sb, uint32_t block,
                               int level, ext2_inode_t *ei, int *freed)
{
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t per_block = block_size / sizeof(uint32_t);
    uint32_t *buf;
    uint32_t i;
    uint32_t delta = 2 << fsi->es.s_log_block_size;

    if (block == 0) return 0;
    if (level == 0) {
        int ret = ext2_free_block(sb, block);
        if (ret < 0)
            return ret;
        if (freed)
            (*freed)++;
        ei->i_blocks -= delta;
        return 0;
    }
    buf = kmalloc(block_size);
    if (!buf) return OS_ERR_NO_MEMORY;
    if (ext2_rw_block(sb, block, buf,true) < 0) {
        kfree(buf);
        return OS_ERR_IO;
    }
    for (i = 0; i < per_block; i++) {
        int ret = buf[i] ? ext2_free_ind_blocks(sb, buf[i], level - 1,
                                                ei, freed) : 0;
        if (ret < 0) {
            kfree(buf);
            return ret;
        }
    }
    int ret = ext2_free_block(sb, block);
    if (ret < 0) {
        kfree(buf);
        return ret;
    }
    if (freed)
        (*freed)++;
    ei->i_blocks -= delta;
    kfree(buf);
    return 0;
}

static int ext2_count_ind_blocks(struct super_block *sb, uint32_t block,
                                int level, uint64_t *count)
{
    if (!block) return 0;
    ++*count;
    if (!level) return 0;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t *buf = kmalloc(fsi->block_size);
    if (!buf) return OS_ERR_NO_MEMORY;
    if (ext2_rw_block(sb, block, buf, true) < 0) {
        kfree(buf);
        return OS_ERR_IO;
    }
    uint32_t per_block = fsi->block_size / sizeof(*buf);
    for (uint32_t i = 0; i < per_block; i++) {
        int ret = ext2_count_ind_blocks(sb, buf[i], level - 1, count);
        if (ret < 0) { kfree(buf); return ret; }
    }
    kfree(buf);
    return 0;
}

static int ext2_count_single_tree(struct super_block *sb, uint32_t root,
                                  uint32_t *count)
{
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t *buf = kmalloc(fsi->block_size);
    if (!buf)
        return OS_ERR_NO_MEMORY;
    if (ext2_rw_block(sb, root, buf, true) < 0) {
        kfree(buf);
        return OS_ERR_IO;
    }
    *count = 1;
    for (uint32_t i = 0; i < fsi->block_size / sizeof(*buf); i++) {
        if (buf[i])
            (*count)++;
    }
    kfree(buf);
    return 0;
}

/* Keep the old blocks allocated until the smaller inode is on disk. */
static int ext2_shrink_within_double(struct inode *inode, uint32_t new_size)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    ext2_inode_t old = *ei;
    uint64_t old_size = inode->size;
    uint32_t block_size = fsi->block_size;
    uint32_t per_block = block_size / sizeof(uint32_t);
    uint32_t new_blocks = ((uint64_t)new_size + block_size - 1) / block_size;
    uint32_t dind_start = new_blocks - EXT2_NDIR_BLOCKS - per_block;
    uint32_t first = dind_start / per_block;
    uint32_t sub_start = dind_start % per_block;
    uint32_t detach_from = first + (sub_start != 0);
    uint32_t root_block = old.i_block[EXT2_DIND_BLOCK];
    uint32_t *root = NULL, *old_root = NULL;
    uint32_t *sub = NULL, *old_sub = NULL;
    uint8_t *tail_backup = NULL;
    uint32_t tail_block = 0;
    uint64_t removed = 0;
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    bool sub_changed = false, root_changed = false;
    bool sub_written = false, root_written = false;
    int freed = 0, ret = OS_ERR_UNCLASSIFIED;

    if (first > per_block)
        return OS_ERR_TOO_LARGE;
    ret = ext2_count_ind_blocks(inode->sb,
                                old.i_block[EXT2_TIND_BLOCK], 3, &removed);
    if (ret < 0) return ret;
    if (root_block) {
        root = kmalloc(block_size);
        old_root = kmalloc(block_size);
        if (!root || !old_root) {
            ret = OS_ERR_NO_MEMORY;
            goto out;
        }
        if (ext2_rw_block(inode->sb, root_block, root, true) < 0) {
            ret = OS_ERR_IO;
            goto out;
        }
        memcpy(old_root, root, block_size);
        if (sub_start && old_root[first]) {
            sub = kmalloc(block_size);
            old_sub = kmalloc(block_size);
            if (!sub || !old_sub) {
                ret = OS_ERR_NO_MEMORY;
                goto out;
            }
            if (ext2_rw_block(inode->sb, old_root[first], sub, true) < 0) {
                ret = OS_ERR_IO;
                goto out;
            }
            memcpy(old_sub, sub, block_size);
            for (uint32_t j = sub_start; j < per_block; j++) {
                if (sub[j]) {
                    sub[j] = 0;
                    removed++;
                    sub_changed = true;
                }
            }
        }
        for (uint32_t i = detach_from; i < per_block; i++) {
            if (root[i]) {
                uint32_t count;
                ret = ext2_count_single_tree(inode->sb, root[i], &count);
                if (ret < 0)
                    goto out;
                removed += count;
                root[i] = 0;
                root_changed = true;
            }
        }
    }
    if (old.i_blocks < (uint64_t)removed * delta) {
        ret = OS_ERR_BAD_FORMAT;
        goto out;
    }
    if (new_size % block_size) {
        tail_block = ext2_bmap(inode, new_size / block_size);
        if ((int32_t)tail_block < 0) {
            ret = (int32_t)tail_block;
            goto out;
        }
        if (tail_block) {
            tail_backup = kmalloc(block_size);
            if (!tail_backup) {
                ret = OS_ERR_NO_MEMORY;
                goto out;
            }
            if (ext2_rw_block(inode->sb, tail_block,
                              tail_backup, true) < 0) {
                ret = OS_ERR_IO;
                goto out;
            }
        }
    }
    ret = ext2_zero_eof_tail(inode, new_size);
    if (ret < 0)
        goto out;

    if (sub_changed) {
        if (ext2_rw_block(inode->sb, old_root[first], sub, false) < 0) {
            ret = OS_ERR_IO;
            goto restore_tail;
        }
        sub_written = true;
    }
    if (root_changed) {
        if (ext2_rw_block(inode->sb, root_block, root, false) < 0) {
            ret = OS_ERR_IO;
            goto restore_pointers;
        }
        root_written = true;
    }
    ei->i_size = new_size;
    ei->i_block[EXT2_TIND_BLOCK] = 0;
    ei->i_blocks = old.i_blocks - removed * delta;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    ret = ext2_write_inode(inode->sb, inode->ino, ei);
    if (ret < 0) {
        *ei = old;
        goto restore_pointers;
    }

    inode->size = new_size;
    if (sub_changed) {
        for (uint32_t j = sub_start; j < per_block; j++) {
            if (old_sub[j]) {
                ret = ext2_free_block(inode->sb, old_sub[j]);
                if (ret < 0)
                    goto free_failed;
                freed++;
            }
        }
    }
    ext2_inode_t release = old;
    if (root_block) {
        for (uint32_t i = detach_from; i < per_block; i++) {
            if (old_root[i]) {
                ret = ext2_free_ind_blocks(inode->sb, old_root[i], 1,
                                           &release, &freed);
                if (ret < 0) goto free_failed;
            }
        }
    }
    if (old.i_block[EXT2_TIND_BLOCK]) {
        ret = ext2_free_ind_blocks(inode->sb,
                                   old.i_block[EXT2_TIND_BLOCK],
                                   3, &release, &freed);
        if (ret < 0) goto free_failed;
    }
    ret = 0;
    goto out;

free_failed:
    if (!freed) {
        bool restored = true;
        if (sub_written &&
            ext2_rw_block(inode->sb, old_root[first], old_sub, false) < 0)
            restored = false;
        if (root_written &&
            ext2_rw_block(inode->sb, root_block, old_root, false) < 0)
            restored = false;
        if (restored) {
            ext2_inode_t committed = *ei;
            *ei = old;
            if (ext2_write_inode(inode->sb, inode->ino, ei) == 0) {
                inode->size = old_size;
                goto restore_tail;
            }
            *ei = committed;
        }
    }
    goto out;

restore_pointers:
    if (sub_written)
        (void)ext2_rw_block(inode->sb, old_root[first], old_sub, false);
    if (root_written)
        (void)ext2_rw_block(inode->sb, root_block, old_root, false);
restore_tail:
    if (tail_backup)
        (void)ext2_rw_block(inode->sb, tail_block, tail_backup, false);
out:
    if (tail_backup) kfree(tail_backup);
    if (old_sub) kfree(old_sub);
    if (sub) kfree(sub);
    if (old_root) kfree(old_root);
    if (root) kfree(root);
    return ret;
}

/* Trim a three-level tree at one boundary. Publish the smaller inode before
 * releasing detached subtrees, so no released block remains reachable. */
static int ext2_shrink_within_triple(struct inode *inode, uint32_t new_size)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    ext2_inode_t old = *ei;
    uint64_t old_size = inode->size;
    uint32_t bs = fsi->block_size;
    uint32_t per = bs / sizeof(uint32_t);
    uint64_t start = EXT2_NDIR_BLOCKS + per + (uint64_t)per * per;
    uint64_t retained = ((uint64_t)new_size + bs - 1) / bs - start;
    uint32_t top = retained / ((uint64_t)per * per);
    uint32_t within_top = retained % ((uint64_t)per * per);
    uint32_t mid = within_top / per;
    uint32_t within_mid = within_top % per;
    uint32_t top_cut = top + (within_top != 0);
    uint32_t mid_cut = mid + (within_mid != 0);
    uint32_t root_block = old.i_block[EXT2_TIND_BLOCK];
    uint32_t *root = NULL, *old_root = NULL;
    uint32_t *middle = NULL, *old_middle = NULL;
    uint32_t *leaf = NULL, *old_leaf = NULL;
    uint8_t *tail_backup = NULL;
    uint32_t tail_block = 0;
    uint64_t removed = 0;
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    int ret = OS_ERR_UNCLASSIFIED, freed = 0;
    bool root_changed = false, middle_changed = false, leaf_changed = false;
    bool root_written = false, middle_written = false, leaf_written = false;

    if (top >= per) return OS_ERR_TOO_LARGE;
    if (root_block) {
        root = kmalloc(bs);
        old_root = kmalloc(bs);
        if (!root || !old_root) { ret = OS_ERR_NO_MEMORY; goto out; }
        if (ext2_rw_block(inode->sb, root_block, root, true) < 0) {
            ret = OS_ERR_IO;
            goto out;
        }
        memcpy(old_root, root, bs);
        if (within_top && old_root[top]) {
            middle = kmalloc(bs);
            old_middle = kmalloc(bs);
            if (!middle || !old_middle) { ret = OS_ERR_NO_MEMORY; goto out; }
            if (ext2_rw_block(inode->sb, old_root[top], middle, true) < 0) {
                ret = OS_ERR_IO;
                goto out;
            }
            memcpy(old_middle, middle, bs);
            if (within_mid && old_middle[mid]) {
                leaf = kmalloc(bs);
                old_leaf = kmalloc(bs);
                if (!leaf || !old_leaf) { ret = OS_ERR_NO_MEMORY; goto out; }
                if (ext2_rw_block(inode->sb, old_middle[mid], leaf, true) < 0) {
                    ret = OS_ERR_IO;
                    goto out;
                }
                memcpy(old_leaf, leaf, bs);
                for (uint32_t i = within_mid; i < per; i++) {
                    if (leaf[i]) {
                        leaf[i] = 0;
                        removed++;
                        leaf_changed = true;
                    }
                }
            }
            for (uint32_t i = mid_cut; i < per; i++) {
                if (!middle[i]) continue;
                ret = ext2_count_ind_blocks(inode->sb, middle[i], 1,
                                             &removed);
                if (ret < 0) goto out;
                middle[i] = 0;
                middle_changed = true;
            }
        }
        for (uint32_t i = top_cut; i < per; i++) {
            if (!root[i]) continue;
            ret = ext2_count_ind_blocks(inode->sb, root[i], 2, &removed);
            if (ret < 0) goto out;
            root[i] = 0;
            root_changed = true;
        }
    }
    if (removed * delta > old.i_blocks) {
        ret = OS_ERR_BAD_FORMAT;
        goto out;
    }
    if (new_size % bs) {
        int phys = ext2_bmap(inode, new_size / bs);
        if (phys < 0) { ret = phys; goto out; }
        tail_block = (uint32_t)phys;
        if (tail_block) {
            tail_backup = kmalloc(bs);
            if (!tail_backup) { ret = OS_ERR_NO_MEMORY; goto out; }
            if (ext2_rw_block(inode->sb, tail_block, tail_backup, true) < 0) {
                ret = OS_ERR_IO;
                goto out;
            }
        }
    }
    ret = ext2_zero_eof_tail(inode, new_size);
    if (ret < 0) goto out;
    if (leaf_changed) {
        leaf_written = true;
        if (ext2_rw_block(inode->sb, old_middle[mid], leaf, false) < 0) {
            ret = OS_ERR_IO;
            goto restore;
        }
    }
    if (middle_changed) {
        middle_written = true;
        if (ext2_rw_block(inode->sb, old_root[top], middle, false) < 0) {
            ret = OS_ERR_IO;
            goto restore;
        }
    }
    if (root_changed) {
        root_written = true;
        if (ext2_rw_block(inode->sb, root_block, root, false) < 0) {
            ret = OS_ERR_IO;
            goto restore;
        }
    }
    ei->i_size = new_size;
    ei->i_blocks = old.i_blocks - removed * delta;
    ext2_touch(ei, EXT2_TOUCH_CTIME | EXT2_TOUCH_MTIME);
    ret = ext2_write_inode(inode->sb, inode->ino, ei);
    if (ret < 0) {
        *ei = old;
        (void)ext2_write_inode(inode->sb, inode->ino, ei);
        goto restore;
    }
    inode->size = new_size;
    if (old_leaf) {
        for (uint32_t i = within_mid; i < per; i++) {
            if (!old_leaf[i]) continue;
            ret = ext2_free_block(inode->sb, old_leaf[i]);
            if (ret < 0) goto free_failed;
            freed++;
        }
    }
    ext2_inode_t release = old;
    if (old_middle) {
        for (uint32_t i = mid_cut; i < per; i++) {
            if (!old_middle[i]) continue;
            ret = ext2_free_ind_blocks(inode->sb, old_middle[i], 1,
                                       &release, &freed);
            if (ret < 0) goto free_failed;
        }
    }
    if (old_root) {
        for (uint32_t i = top_cut; i < per; i++) {
            if (!old_root[i]) continue;
            ret = ext2_free_ind_blocks(inode->sb, old_root[i], 2,
                                       &release, &freed);
            if (ret < 0) goto free_failed;
        }
    }
    ret = 0;
    goto out;

free_failed:
    /* Once a block is freed, old pointers cannot safely be restored. */
    if (freed) goto out;
    *ei = old;
    if (ext2_write_inode(inode->sb, inode->ino, ei) == 0) {
        inode->size = old_size;
        goto restore;
    }
    ei->i_size = new_size;
    ei->i_blocks = old.i_blocks - removed * delta;
    goto out;

restore:
    if (root_written)
        (void)ext2_rw_block(inode->sb, root_block, old_root, false);
    if (middle_written)
        (void)ext2_rw_block(inode->sb, old_root[top], old_middle, false);
    if (leaf_written)
        (void)ext2_rw_block(inode->sb, old_middle[mid], old_leaf, false);
    if (tail_backup)
        (void)ext2_rw_block(inode->sb, tail_block, tail_backup, false);
out:
    if (tail_backup) kfree(tail_backup);
    if (old_leaf) kfree(old_leaf);
    if (leaf) kfree(leaf);
    if (old_middle) kfree(old_middle);
    if (middle) kfree(middle);
    if (old_root) kfree(old_root);
    if (root) kfree(root);
    return ret;
}

static int ext2_bmap_alloc(struct inode *inode, uint32_t logical_block,
                           bool *dirty, bool *new_data)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    struct ext2_inode *ei = (struct ext2_inode *)inode->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t per_block = block_size / sizeof(uint32_t);
    uint32_t ind_blocks = per_block;
    uint32_t dind_blocks = per_block * per_block;
    uint32_t *ind_buf = NULL;
    uint32_t *dind_buf = NULL;
    uint32_t new_block;
    uint32_t delta = 2 << fsi->es.s_log_block_size;
    int ret;
    if (new_data)
        *new_data = false;

    /* 直接块 */
    if (logical_block < EXT2_NDIR_BLOCKS) {
        if (ei->i_block[logical_block] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0)
                return (int32_t)new_block;
            ei->i_block[logical_block] = new_block;
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
            if (new_data)
                *new_data = true;
        }
        return ei->i_block[logical_block];
    }

    /* 一级间接块 */
    if (logical_block < EXT2_NDIR_BLOCKS + ind_blocks) {
        uint32_t index = logical_block - EXT2_NDIR_BLOCKS;
        if (ei->i_block[EXT2_IND_BLOCK] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0)
                return (int32_t)new_block;
            int zeroed = ext2_set_block_all_zero(inode->sb, new_block,
                                                  block_size);
            if (zeroed < 0) {
                ext2_free_block(inode->sb, new_block);
                return zeroed;
            }
            ei->i_block[EXT2_IND_BLOCK] = new_block;
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
        }
        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        /* 读取间接块（可能为空，需要初始化） */
        if (ext2_rw_block(inode->sb, ei->i_block[EXT2_IND_BLOCK], ind_buf,true) < 0) {
            kfree(ind_buf);
            return OS_ERR_IO;
        }
        if (ind_buf[index] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0) {
                kfree(ind_buf);
                return (int32_t)new_block;
            }
            ind_buf[index] = new_block;
            if (ext2_rw_block(inode->sb, ei->i_block[EXT2_IND_BLOCK],
                              ind_buf, false) < 0) {
                ext2_free_block(inode->sb, new_block);
                kfree(ind_buf);
                return OS_ERR_IO;
            }
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
            if (new_data)
                *new_data = true;
        }
        ret = ind_buf[index];
        kfree(ind_buf);
        return ret;
    }

    /* 二级间接块 */
    if (logical_block < EXT2_NDIR_BLOCKS + ind_blocks + dind_blocks) {
        uint32_t offset = logical_block - (EXT2_NDIR_BLOCKS + ind_blocks);
        uint32_t dind_idx = offset / per_block;
        uint32_t ind_idx = offset % per_block;
        if (ei->i_block[EXT2_DIND_BLOCK] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0)
                return (int32_t)new_block;
            int zeroed = ext2_set_block_all_zero(inode->sb, new_block,
                                                  block_size);
            if (zeroed < 0) {
                ext2_free_block(inode->sb, new_block);
                return zeroed;
            }
            ei->i_block[EXT2_DIND_BLOCK] = new_block;
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
        }
        /* 读二级间接块 */
        dind_buf = kmalloc(block_size);
        if (!dind_buf) return OS_ERR_NO_MEMORY;
        if (ext2_rw_block(inode->sb, ei->i_block[EXT2_DIND_BLOCK], dind_buf,true) < 0) {
            kfree(dind_buf);
            return OS_ERR_IO;
        }
        if (dind_buf[dind_idx] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0) {
                kfree(dind_buf);
                return (int32_t)new_block;
            }
            int zeroed = ext2_set_block_all_zero(inode->sb, new_block,
                                                  block_size);
            if (zeroed < 0) {
                ext2_free_block(inode->sb, new_block);
                kfree(dind_buf);
                return zeroed;
            }
            dind_buf[dind_idx] = new_block;
            if (ext2_rw_block(inode->sb, ei->i_block[EXT2_DIND_BLOCK],
                              dind_buf, false) < 0) {
                ext2_free_block(inode->sb, new_block);
                kfree(dind_buf);
                return OS_ERR_IO;
            }
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
        }
        uint32_t ind_block = dind_buf[dind_idx];
        kfree(dind_buf);

        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        if (ext2_rw_block(inode->sb, ind_block, ind_buf,true) < 0) {
            kfree(ind_buf);
            return OS_ERR_IO;
        }
        if (ind_buf[ind_idx] == 0) {
            new_block = ext2_alloc_block(inode->sb);
            if ((int32_t)new_block < 0) {
                kfree(ind_buf);
                return (int32_t)new_block;
            }
            ind_buf[ind_idx] = new_block;
            if (ext2_rw_block(inode->sb, ind_block, ind_buf, false) < 0) {
                ext2_free_block(inode->sb, new_block);
                kfree(ind_buf);
                return OS_ERR_IO;
            }
            ei->i_blocks += delta;
            if (dirty)
                *dirty = true;
            if (new_data)
                *new_data = true;
        }
        ret = ind_buf[ind_idx];
        kfree(ind_buf);
        return ret;
    }

    uint64_t triple_start = EXT2_NDIR_BLOCKS + ind_blocks +
                            (uint64_t)dind_blocks;
    uint64_t triple_capacity = (uint64_t)per_block * per_block * per_block;
    if ((uint64_t)logical_block < triple_start + triple_capacity) {
        uint64_t offset = (uint64_t)logical_block - triple_start;
        uint32_t indices[3] = {
            offset / ((uint64_t)per_block * per_block),
            (offset / per_block) % per_block,
            offset % per_block
        };
        uint32_t *entries = kmalloc(block_size);
        if (!entries) return OS_ERR_NO_MEMORY;
        uint32_t parent = ei->i_block[EXT2_TIND_BLOCK];
        if (!parent) {
            int allocated = ext2_alloc_block(inode->sb);
            if (allocated < 0) { kfree(entries); return allocated; }
            parent = (uint32_t)allocated;
            int zeroed = ext2_set_block_all_zero(inode->sb, parent, block_size);
            if (zeroed < 0) {
                (void)ext2_free_block(inode->sb, parent);
                kfree(entries);
                return zeroed;
            }
            ei->i_block[EXT2_TIND_BLOCK] = parent;
            ei->i_blocks += delta;
            if (dirty) *dirty = true;
        }
        for (int level = 0; level < 3; level++) {
            if (ext2_rw_block(inode->sb, parent, entries, true) < 0) {
                kfree(entries);
                return OS_ERR_IO;
            }
            uint32_t child = entries[indices[level]];
            if (!child) {
                int allocated = ext2_alloc_block(inode->sb);
                if (allocated < 0) { kfree(entries); return allocated; }
                child = (uint32_t)allocated;
                if (level < 2) {
                    int zeroed = ext2_set_block_all_zero(inode->sb, child,
                                                           block_size);
                    if (zeroed < 0) {
                        (void)ext2_free_block(inode->sb, child);
                        kfree(entries);
                        return zeroed;
                    }
                }
                entries[indices[level]] = child;
                if (ext2_rw_block(inode->sb, parent, entries, false) < 0) {
                    (void)ext2_free_block(inode->sb, child);
                    kfree(entries);
                    return OS_ERR_IO;
                }
                ei->i_blocks += delta;
                if (dirty) *dirty = true;
                if (level == 2 && new_data) *new_data = true;
            }
            parent = child;
        }
        kfree(entries);
        return parent;
    }

    /* 超出范围 */
    return OS_ERR_TOO_LARGE;
}

static int ext2_write_inode(struct super_block *sb, uint32_t ino, struct ext2_inode *ei)
{
    ext2_fs_info_t *fsi = sb->private_data;
    bool extended = fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE;
    if (get_time() > (uint64_t)(extended ? EXT2_EXT_TIME_MAX : INT32_MAX))
        return OS_ERR_UNSUPPORTED;
    uint32_t block_size = fsi->block_size;
    uint32_t inode_size = fsi->inode_size;
    uint32_t group = (ino - 1) / fsi->es.s_inodes_per_group;
    uint32_t index = (ino - 1) % fsi->es.s_inodes_per_group;

    /* 获取块组描述符 */
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];
    uint32_t inode_table_start = gd->bg_inode_table;
    uint32_t inodes_per_block = block_size / inode_size;
    uint32_t inode_block = inode_table_start + index / inodes_per_block;
    uint32_t inode_offset = (index % inodes_per_block) * inode_size;

    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf) return OS_ERR_NO_MEMORY;
    /* Several inodes share a disk block. Keep its read/modify/write atomic
       with respect to all inode updates in this block group. */
    mutex_lock(&gd->inode_table_lock);
    if (ext2_rw_block(sb, inode_block, block_buf, true) < 0) {
        mutex_unlock(&gd->inode_table_lock);
        kfree(block_buf);
        return OS_ERR_IO;
    }
    uint32_t copy_size = 128;
    if (extended) {
        if (ei->i_extra_isize < 16 || (ei->i_extra_isize & 3U) ||
            ei->i_extra_isize > inode_size - 128) {
            mutex_unlock(&gd->inode_table_lock);
            kfree(block_buf);
            return OS_ERR_BAD_FORMAT;
        }
        uint32_t extra = ei->i_extra_isize;
        if (extra > sizeof(*ei) - 128)
            extra = sizeof(*ei) - 128;
        copy_size += extra;
    }
    memcpy(block_buf + inode_offset, ei, copy_size);
    if (ext2_rw_block(sb, inode_block, block_buf, false) < 0) {
        mutex_unlock(&gd->inode_table_lock);
        kfree(block_buf);
        return OS_ERR_IO;
    }
    mutex_unlock(&gd->inode_table_lock);
    kfree(block_buf);
    return 0;
}

static inline uint16_t EXT2_DIR_REC_LEN(uint16_t name_len)
{
    uint16_t len = offsetof(struct ext2_dir_entry_2, name) + name_len;
    // ext2 实际存储没有null，但目录项长度需要4字节对齐
    len = (len + 3) & ~3;
    return len;
}

/* The namespace lock serializes names; i_meta_lock also excludes stat and
 * direct reads of an already open directory while its size/mapping changes. */
static int ext2_dir_add_entry_locked(struct inode *dir, const char *name,
                                     uint32_t ino, uint8_t file_type)
{
    ext2_fs_info_t *fsi = dir->sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t name_len = strlen(name);
    if (name_len == 0 || name_len > UINT8_MAX)
        return OS_ERR_INVALID;
    uint16_t rec_len = EXT2_DIR_REC_LEN(name_len);  // 计算对齐后的长度
    if (rec_len > block_size)
        return OS_ERR_TOO_LARGE;
    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf)
        return OS_ERR_NO_MEMORY;
    int error = OS_ERR_UNCLASSIFIED;
    uint32_t blocks = (dir->size + block_size - 1) / block_size;
    uint32_t block_idx;
    uint32_t phys_block;
    uint32_t candidate_block = 0;
    uint32_t candidate_offset = 0;
    bool candidate_empty = false;

    // 扫完整个目录才可写入：前面的空位不能掩盖后面的同名项。
    for (block_idx = 0; block_idx < blocks; block_idx++) {
        phys_block = ext2_bmap(dir, block_idx);
        if (phys_block == 0) continue; // 空洞块，跳过
        if ((int32_t)phys_block < 0) {
            error = (int32_t)phys_block;
            goto fail;
        }
        if (ext2_rw_block(dir->sb, phys_block, block_buf,true) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }

        uint32_t offset = 0;
        while (offset < block_size) {
            if (!ext2_dir_entry_valid(block_buf, block_size, offset)) {
                error = OS_ERR_BAD_FORMAT;
                goto fail;
            }
            struct ext2_dir_entry_2 *de = (struct ext2_dir_entry_2 *)(block_buf + offset);
            uint32_t min_len = EXT2_DIR_REC_LEN(de->name_len);
            uint32_t free_space = de->rec_len - min_len;
            if (de->inode && de->name_len == name_len &&
                strncmp(de->name, name, name_len) == 0) {
                error = OS_ERR_EXISTS;
                goto fail;
            }
            if (!candidate_block &&
                ((de->inode == 0 && de->rec_len >= rec_len) ||
                 (de->inode != 0 && free_space >= rec_len))) {
                candidate_block = phys_block;
                candidate_offset = offset;
                candidate_empty = de->inode == 0;
            }
            offset += de->rec_len;
        }
    }

    if (candidate_block) {
        if (ext2_rw_block(dir->sb, candidate_block, block_buf, true) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }
        if (!ext2_dir_entry_valid(block_buf, block_size, candidate_offset)) {
            error = OS_ERR_BAD_FORMAT;
            goto fail;
        }
        struct ext2_dir_entry_2 *de = (void *)(block_buf + candidate_offset);
        if (candidate_empty) {
            if (de->inode || de->rec_len < rec_len)
                goto fail;
            de->inode = ino;
            de->name_len = name_len;
            de->file_type = file_type;
            memcpy(de->name, (void *)name, name_len);
        } else {
            uint16_t min_len = EXT2_DIR_REC_LEN(de->name_len);
            if (!de->inode || de->rec_len - min_len < rec_len)
                goto fail;
            struct ext2_dir_entry_2 *new_de = (void *)((char *)de + min_len);
            new_de->inode = ino;
            new_de->rec_len = de->rec_len - min_len;
            new_de->name_len = name_len;
            new_de->file_type = file_type;
            memcpy(new_de->name, (void *)name, name_len);
            de->rec_len = min_len;
        }
        if (ext2_rw_block(dir->sb, candidate_block, block_buf, false) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }
        kfree(block_buf);
        return 0;
    }

    // 所有现有块都不够空间，分配新块。
    uint32_t new_block_idx = blocks;  // 新的逻辑块号
    ext2_inode_t *dir_ei = dir->private_data;
    uint32_t old_ind = dir_ei->i_block[EXT2_IND_BLOCK];
    uint32_t old_dind = dir_ei->i_block[EXT2_DIND_BLOCK];
    uint32_t old_mid = 0;
    uint32_t per_block = block_size / sizeof(uint32_t);
    int existing = ext2_bmap(dir, new_block_idx);
    if (existing != 0) {
        error = existing < 0 ? existing : OS_ERR_BAD_FORMAT;
        goto fail;
    }
    if (new_block_idx >= EXT2_NDIR_BLOCKS + per_block && old_dind) {
        if (ext2_rw_block(dir->sb, old_dind, block_buf, true) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }
        uint32_t index = (new_block_idx - EXT2_NDIR_BLOCKS - per_block) /
                         per_block;
        old_mid = ((uint32_t *)block_buf)[index];
    }
    bool new_data = false;
    uint32_t phys_new_block = ext2_bmap_alloc(dir, new_block_idx, NULL,
                                              &new_data);
    if ((int32_t)phys_new_block < 0) {
        error = (int32_t)phys_new_block;
        int rollback = ext2_rollback_dir_growth(dir, new_block_idx, 0,
                                                old_ind, old_dind, old_mid,
                                                block_buf);
        if (rollback < 0)
            error = rollback;
        goto fail;
    }
    if (!new_data) {
        error = OS_ERR_BAD_FORMAT;
        goto fail;
    }
    memset(block_buf, 0, block_size);
    struct ext2_dir_entry_2 *new_de = (struct ext2_dir_entry_2 *)block_buf;
    new_de->inode = ino;
    new_de->rec_len = block_size;
    new_de->name_len = name_len;
    new_de->file_type = file_type;
    memcpy(new_de->name, (void*)name, name_len);

    if (ext2_rw_block(dir->sb, phys_new_block, block_buf,false) < 0) {
        error = OS_ERR_IO;
        int rollback = ext2_rollback_dir_growth(dir, new_block_idx,
                                                phys_new_block, old_ind,
                                                old_dind, old_mid, block_buf);
        if (rollback < 0)
            error = rollback;
        goto fail;
    }

    // 更新目录大小
    dir->size += block_size;
    dir_ei->i_size = dir->size;
    int written = ext2_write_inode(dir->sb, dir->ino, dir_ei);
    if (written < 0) {
        error = written;
        dir->size -= block_size;
        dir_ei->i_size = dir->size;
        int rollback = ext2_rollback_dir_growth(dir, new_block_idx,
                                                phys_new_block, old_ind,
                                                old_dind, old_mid, block_buf);
        if (rollback < 0)
            error = rollback;
        goto fail;
    }
    kfree(block_buf);
    return 0;

fail:
    kfree(block_buf);
    return error;
}

static int ext2_dir_remove_entry_locked(struct inode *dir, const char *name,
                                        uint32_t ino, uint8_t *removed_type)
{
    struct super_block *sb = dir->sb;
    ext2_fs_info_t *fsi = sb->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t blocks = (dir->size + block_size - 1) / block_size;
    uint32_t name_len = strlen(name);
    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf) return OS_ERR_NO_MEMORY;

    for (uint32_t blk = 0; blk < blocks; blk++) {
        uint32_t phys = ext2_bmap(dir, blk);
        if ((int32_t)phys < 0) {
            kfree(block_buf);
            return (int32_t)phys;
        }
        if (phys == 0) continue;
        if (ext2_rw_block(sb, phys, block_buf, true) < 0) {
            kfree(block_buf);
            return OS_ERR_IO;
        }
        uint32_t offset = 0;
        struct ext2_dir_entry_2 *prev = NULL;
        while (offset < block_size) {
            if (!ext2_dir_entry_valid(block_buf, block_size, offset)) {
                kfree(block_buf);
                return OS_ERR_BAD_FORMAT;
            }
            struct ext2_dir_entry_2 *de = (struct ext2_dir_entry_2 *)(block_buf + offset);
            if (de->inode == ino && de->name_len == name_len &&
                strncmp(de->name, name, name_len) == 0) {
                // 标记删除
                de->inode = 0;
                de->name_len = 0;
                // 与前一项合并（如果前一项空闲）
                if (prev) {
                    prev->rec_len += de->rec_len;
                    // 再尝试与后一项合并
                    uint32_t next_off = offset + de->rec_len;
                    if (next_off < block_size) {
                        if (!ext2_dir_entry_valid(block_buf, block_size, next_off)) {
                            kfree(block_buf);
                            return OS_ERR_BAD_FORMAT;
                        }
                        struct ext2_dir_entry_2 *next = (struct ext2_dir_entry_2 *)(block_buf + next_off);
                        if (next->inode == 0) {
                            prev->rec_len += next->rec_len;
                        }
                    }
                } else {
                    // 尝试与后一项合并
                    uint32_t next_off = offset + de->rec_len;
                    if (next_off < block_size) {
                        if (!ext2_dir_entry_valid(block_buf, block_size, next_off)) {
                            kfree(block_buf);
                            return OS_ERR_BAD_FORMAT;
                        }
                        struct ext2_dir_entry_2 *next = (struct ext2_dir_entry_2 *)(block_buf + next_off);
                        if (next->inode == 0) {
                            de->rec_len += next->rec_len;
                        }
                    }
                }
                if (ext2_rw_block(sb, phys, block_buf,false) < 0) {
                    kfree(block_buf);
                    return OS_ERR_IO;
                }
                if (removed_type)
                    *removed_type = de->file_type;
                kfree(block_buf);
                return 0;
            }
            prev = de;
            offset += de->rec_len;
        }
    }
    kfree(block_buf);
    return OS_ERR_NOT_FOUND;
}

static int ext2_dir_add_entry(struct inode *dir, const char *name,
                              uint32_t ino, uint8_t file_type)
{
    write_lock(&dir->i_meta_lock);
    int ret = ext2_dir_add_entry_locked(dir, name, ino, file_type);
    write_unlock(&dir->i_meta_lock);
    return ret;
}

static int ext2_dir_remove_entry(struct inode *dir, const char *name,
                                 uint32_t ino, uint8_t *removed_type)
{
    write_lock(&dir->i_meta_lock);
    int ret = ext2_dir_remove_entry_locked(dir, name, ino, removed_type);
    write_unlock(&dir->i_meta_lock);
    return ret;
}

static inode_t *ext2_iget(struct super_block *sb, uint32_t ino, int *error)
{
    struct ext2_inode ei;
    inode_t *inode = ext2_inode_cached_get(sb, ino);
    if (inode)
        return inode;

    int result = ext2_read_inode(sb, ino, &ei);
    if (result < 0) {
        *error = result;
        return NULL;
    }

    inode = ext2_create_VFS_inode(sb, &ei, ino);
    if (!inode)
        *error = OS_ERR_NO_MEMORY;
    return inode;
}

static int ext2_bmap(struct inode *inode, uint32_t logical_block)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    struct ext2_inode *ei = (struct ext2_inode *)inode->private_data;
    uint32_t block_size = fsi->block_size;
    uint32_t per_block = block_size / sizeof(uint32_t);  // 每块可存块指针数
    uint32_t ind_blocks = per_block;                      // 一级间接块数
    uint32_t dind_blocks = per_block * per_block;         // 二级间接块数
    uint64_t tind_start = EXT2_NDIR_BLOCKS + ind_blocks +
                          (uint64_t)dind_blocks;
    uint64_t tind_blocks = (uint64_t)per_block * per_block * per_block;

    uint32_t *ind_buf = NULL;
    int ret = 0;

    // 直接块
    if (logical_block < EXT2_NDIR_BLOCKS) {
        return ei->i_block[logical_block];
    }

    // 一级间接块
    if (logical_block < EXT2_NDIR_BLOCKS + ind_blocks) {
        uint32_t index = logical_block - EXT2_NDIR_BLOCKS;
        if (ei->i_block[EXT2_IND_BLOCK] == 0)
            return 0;  // 空洞
        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        if (ext2_rw_block(inode->sb, ei->i_block[EXT2_IND_BLOCK], ind_buf, true) < 0) {
            kfree(ind_buf);
            return OS_ERR_IO;
        }
        ret = ind_buf[index];
        kfree(ind_buf);
        return ret;
    }

    // 二级间接块
    if (logical_block < EXT2_NDIR_BLOCKS + ind_blocks + dind_blocks) {
        uint32_t offset = logical_block - (EXT2_NDIR_BLOCKS + ind_blocks);
        uint32_t dind_idx = offset / per_block;       // 一级间接块索引
        uint32_t ind_idx = offset % per_block;        // 二级间接块内的索引
        if (ei->i_block[EXT2_DIND_BLOCK] == 0)
            return 0;
        // 读二级间接块
        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        if (ext2_rw_block(inode->sb, ei->i_block[EXT2_DIND_BLOCK], ind_buf, true) < 0) {
            kfree(ind_buf);
            return OS_ERR_IO;
        }
        uint32_t ind_block = ind_buf[dind_idx];
        kfree(ind_buf);
        if (ind_block == 0)
            return 0;
        // 读一级间接块
        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        if (ext2_rw_block(inode->sb, ind_block, ind_buf, true) < 0) {
            kfree(ind_buf);
            return OS_ERR_IO;
        }
        ret = ind_buf[ind_idx];
        kfree(ind_buf);
        return ret;
    }

    if ((uint64_t)logical_block < tind_start + tind_blocks) {
        if (!ei->i_block[EXT2_TIND_BLOCK]) return 0;
        uint64_t offset = (uint64_t)logical_block - tind_start;
        uint32_t indices[3] = {
            offset / ((uint64_t)per_block * per_block),
            (offset / per_block) % per_block,
            offset % per_block
        };
        uint32_t parent = ei->i_block[EXT2_TIND_BLOCK];
        ind_buf = kmalloc(block_size);
        if (!ind_buf) return OS_ERR_NO_MEMORY;
        for (int level = 0; level < 3; level++) {
            if (ext2_rw_block(inode->sb, parent, ind_buf, true) < 0) {
                kfree(ind_buf);
                return OS_ERR_IO;
            }
            parent = ind_buf[indices[level]];
            if (!parent) break;
        }
        kfree(ind_buf);
        return parent;
    }

    return OS_ERR_TOO_LARGE;  // 超出范围
}

static int ext2_bmap_range(struct inode *inode, uint32_t logical_block,
                           uint32_t count, uint32_t *blocks,
                           uint32_t *ind_buf, uint32_t *dind_buf)
{
    ext2_fs_info_t *fsi = inode->sb->private_data;
    ext2_inode_t *ei = inode->private_data;
    uint32_t per_block = fsi->block_size / sizeof(uint32_t);
    uint64_t logical = logical_block;
    while (count) {
        uint32_t take;
        if (logical < EXT2_NDIR_BLOCKS) {
            take = EXT2_NDIR_BLOCKS - logical;
            if (take > count) take = count;
            memcpy(blocks, &ei->i_block[logical], take * sizeof(*blocks));
        } else if (logical < EXT2_NDIR_BLOCKS + per_block) {
            uint32_t index = logical - EXT2_NDIR_BLOCKS;
            take = per_block - index;
            if (take > count) take = count;
            if (!ei->i_block[EXT2_IND_BLOCK]) {
                memset(blocks, 0, take * sizeof(*blocks));
            } else {
                if (ext2_rw_block(inode->sb, ei->i_block[EXT2_IND_BLOCK],
                                  ind_buf, true) < 0) return OS_ERR_IO;
                memcpy(blocks, ind_buf + index, take * sizeof(*blocks));
            }
        } else if (logical < EXT2_NDIR_BLOCKS + per_block +
                             (uint64_t)per_block * per_block) {
            uint64_t offset = logical - EXT2_NDIR_BLOCKS - per_block;
            uint32_t top = (uint32_t)(offset / per_block);
            uint32_t index = (uint32_t)(offset % per_block);
            take = per_block - index;
            if (take > count) take = count;
            if (!ei->i_block[EXT2_DIND_BLOCK]) {
                memset(blocks, 0, take * sizeof(*blocks));
            } else {
                if (ext2_rw_block(inode->sb, ei->i_block[EXT2_DIND_BLOCK],
                                  dind_buf, true) < 0) return OS_ERR_IO;
                uint32_t child = dind_buf[top];
                if (!child) {
                    memset(blocks, 0, take * sizeof(*blocks));
                } else {
                    if (ext2_rw_block(inode->sb, child, ind_buf, true) < 0)
                        return OS_ERR_IO;
                    memcpy(blocks, ind_buf + index, take * sizeof(*blocks));
                }
            }
        } else {
            /* The read window is small. Reuse the checked three-level walk
             * here; it avoids allocating a third scratch block per read. */
            int phys = ext2_bmap(inode, (uint32_t)logical);
            if (phys < 0) return phys;
            blocks[0] = (uint32_t)phys;
            take = 1;
        }
        logical += take;
        blocks += take;
        count -= take;
    }
    return 0;
}

static inode_t *ext2_create_VFS_inode(struct super_block *sb, struct ext2_inode *ei,uint64_t ino)
{
    inode_t *inode = kmalloc(sizeof(inode_t));
    if (!inode) return NULL;
    ext2_inode_t *ext2inode = kmalloc(sizeof(ext2_inode_t));
    if (!ext2inode) {
        kfree(inode);
        return NULL;
    }
    memset(inode, 0, sizeof(inode_t));
    inode->data_cache = NULL;
    inode->ino = ino;
    inode->mode = ei->i_mode;
    inode->size = ei->i_size;
    inode->sb = sb;
    atomic_set(&inode->refcount, 1);
    if (S_ISDIR(ei->i_mode)) {
        atomic_set(&inode->link_count, 1);   // 目录：VFS 中固定为 1
    } else {
        atomic_set(&inode->link_count, ei->i_links_count);
    }
    inode->inode_ops = &ext2_inode_ops;
    inode->default_file_ops = &ext2_file_ops;
    inode->private_data = ext2inode;
    rwlock_init(&inode->i_meta_lock);
    mutex_init(&inode->i_data_lock);
    INIT_LIST_HEAD(&inode->lru_node);
    memcpy(ext2inode,ei,sizeof(ext2_inode_t));
    return ext2_inode_cache_publish(inode);
}

static int ext2_read_inode(struct super_block *sb, uint32_t ino, struct ext2_inode *ei)
{
    ext2_fs_info_t *fsi = sb->private_data;
    if (!fsi || !fsi->group_descs || ino == 0 || ino > fsi->es.s_inodes_count)
        return OS_ERR_BAD_FORMAT;

    uint32_t block_size = fsi->block_size;
    uint32_t inodes_per_group = fsi->es.s_inodes_per_group;
    uint32_t group = (ino - 1) / inodes_per_group;
    uint32_t index = (ino - 1) % inodes_per_group;
    if (group >= fsi->group_count)
        return OS_ERR_BAD_FORMAT;

    /* The table location is fixed after mount; group_descs already caches it.
       Writers serialize whole table-block updates with this group's lock. */
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];
    uint32_t inode_table_start = gd->bg_inode_table;

    // 计算inode所在块
    uint32_t inode_size = fsi->inode_size;
    uint32_t inodes_per_block = block_size / inode_size;
    uint32_t inode_block = inode_table_start + index / inodes_per_block;
    uint32_t inode_offset = (index % inodes_per_block) * inode_size;

    // 读取inode块
    uint8_t *inode_buf = kmalloc(block_size);
    if (!inode_buf)
        return OS_ERR_NO_MEMORY;
    mutex_lock(&gd->inode_table_lock);
    if (ext2_rw_block(sb, inode_block, inode_buf,true) < 0) {
        mutex_unlock(&gd->inode_table_lock);
        kfree(inode_buf);
        return OS_ERR_IO;
    }
    memset(ei, 0, sizeof(*ei));
    uint32_t copy_size = 128;
    if (fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE)
        copy_size = inode_size < sizeof(*ei) ? inode_size : sizeof(*ei);
    memcpy(ei, inode_buf + inode_offset, copy_size);
    mutex_unlock(&gd->inode_table_lock);

    kfree(inode_buf);
    if (fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE) {
        if (ei->i_extra_isize < 16 || (ei->i_extra_isize & 3U) ||
            ei->i_extra_isize > inode_size - 128 ||
            ei->i_extra_isize < fsi->es.s_min_extra_isize)
            return OS_ERR_BAD_FORMAT;
    }
    /* A superblock may advertise DIR_INDEX without any directory using it.
     * The on-disk htree layout needs its own iterator and update protocol. */
    if (S_ISDIR(ei->i_mode) && (ei->i_flags & EXT2_INDEX_FL))
        return OS_ERR_UNSUPPORTED;
    if (S_ISREG(ei->i_mode) && ei->i_dir_acl)
        return OS_ERR_UNSUPPORTED; /* upper file-size bits are not implemented */
    return 0;
}

static int ext2_rw_block(struct super_block *sb, uint32_t block_no, void *buf,bool read)
{
    if (!sb || !sb->part || !buf) return -1;
    partition_t *part = sb->part;
    block_device_t *dev = &part->device;
    uint32_t ext2_block_size = 1024;  // 默认，读取超级块前使用
    if (sb->private_data) {
        struct ext2_super_block *es = (struct ext2_super_block *)sb->private_data;
        ext2_block_size = 1024 << es->s_log_block_size;
    }
    uint32_t dev_block_size = dev->block_size;
    if (!dev_block_size || ext2_block_size < dev_block_size ||
        ext2_block_size % dev_block_size)
        return -1;
    uint32_t sectors_per_block = ext2_block_size / dev_block_size;
    uint64_t lba = (uint64_t)block_no * sectors_per_block;
    if (read)
        return dev->read(dev, lba, sectors_per_block, buf);
    else
        return partition_write_fs(dev, lba, sectors_per_block, buf);
}

static int ext2_rw_super(struct super_block *sb, void *buf, bool read)
{
    if (!sb || !sb->part || !buf) return OS_ERR_INVALID;
    block_device_t *dev = &sb->part->device;
    if (!dev->read || (!read && !dev->write)) return OS_ERR_UNAVAILABLE;
    if (dev->block_size == 512)
        return read ? dev->read(dev, 2, 2, buf) :
                      partition_write_fs(dev, 2, 2, buf);
    if (dev->block_size != 4096) return OS_ERR_UNSUPPORTED;

    /* The 1024-byte primary superblock shares LBA 0 with other data. */
    uint8_t *sector = kmalloc(4096);
    if (!sector) return OS_ERR_NO_MEMORY;
    int ret = dev->read(dev, 0, 1, sector);
    if (ret == 0) {
        if (read)
            memcpy(buf, sector + 1024, 1024);
        else {
            memcpy(sector + 1024, buf, 1024);
            ret = partition_write_fs(dev, 0, 1, sector);
        }
    }
    kfree(sector);
    return ret;
}

static int ext2_read_super(struct super_block *sb, struct ext2_super_block *es)
{
    _Alignas(2) uint8_t buffer[1024];
    int ret;

    if (!sb || !sb->part || !sb->part->device.read)
        return OS_ERR_INVALID;
    if (sb->part->device.block_size != 512 &&
        sb->part->device.block_size != 4096)
        return OS_ERR_UNSUPPORTED;

    ret = ext2_rw_super(sb, buffer, true);
    if (ret < 0) {
        klogf(KLOG_ERROR, "ext2", "%s: superblock read failed (%d)",
              sb->part->device.name, ret);
        return ret == OS_ERR_NO_MEMORY ? ret : OS_ERR_IO;
    }
    memcpy(es, buffer, sizeof(struct ext2_super_block));
    if (es->s_magic != EXT2_SUPER_MAGIC || es->s_log_block_size > 2) {
        klogf(KLOG_WARN, "ext2", "%s: invalid superblock magic=%#x block_log=%u",
              sb->part->device.name, es->s_magic, es->s_log_block_size);
        return OS_ERR_BAD_FORMAT;
    }
    /* This driver writes ext2 block maps and 32-byte group descriptors.
     * An ext4 volume with extents, checksums or another unimplemented
     * feature must not be mounted writable through the ext2 path. */
    if (es->s_rev_level > EXT2_DYNAMIC_REV) {
        klogf(KLOG_WARN, "ext2", "%s: unsupported revision %u",
              sb->part->device.name, es->s_rev_level);
        return OS_ERR_UNSUPPORTED;
    }
    if (es->s_rev_level != EXT2_DYNAMIC_REV ||
        !(es->s_feature_incompat & EXT2_FEATURE_INCOMPAT_FILETYPE)) {
        klogf(KLOG_WARN, "ext2", "%s: FILETYPE feature required for writable mount",
              sb->part->device.name);
        return OS_ERR_UNSUPPORTED;
    }
    if (((es->s_feature_compat &
          ~(EXT2_FEATURE_COMPAT_EXT_ATTR |
            EXT2_FEATURE_COMPAT_RESIZE_INO |
            EXT2_FEATURE_COMPAT_DIR_INDEX)) ||
         (es->s_feature_incompat & ~EXT2_FEATURE_INCOMPAT_FILETYPE) ||
         (es->s_feature_ro_compat &
          ~(EXT2_FEATURE_RO_COMPAT_SPARSE_SUPER |
            EXT2_FEATURE_RO_COMPAT_LARGE_FILE |
            EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE))))
    {
        klogf(KLOG_WARN, "ext2", "%s: unsupported features compat=%#x incompat=%#x ro=%#x",
              sb->part->device.name, es->s_feature_compat,
              es->s_feature_incompat, es->s_feature_ro_compat);
        return OS_ERR_UNSUPPORTED;
    }
    uint32_t block_size = 1024U << es->s_log_block_size;
    if (block_size < sb->part->device.block_size)
        return OS_ERR_BAD_FORMAT;
    uint32_t inode_size = EXT2_INODE_SIZE(es);
    if (es->s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE) {
        if (inode_size != 256 || es->s_min_extra_isize < 16 ||
            (es->s_min_extra_isize & 3U) ||
            (es->s_want_extra_isize & 3U) ||
            es->s_min_extra_isize > inode_size - 128 ||
            es->s_want_extra_isize < es->s_min_extra_isize ||
            es->s_want_extra_isize > inode_size - 128)
            return OS_ERR_BAD_FORMAT;
    }
    if (get_time() > (uint64_t)((es->s_feature_ro_compat &
                                 EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE) ?
                                EXT2_EXT_TIME_MAX : INT32_MAX))
        return OS_ERR_UNSUPPORTED; /* No read-only mount mode for legacy disks. */
    if (es->s_first_data_block != (block_size == 1024 ? 1U : 0U) ||
        es->s_blocks_count <= es->s_first_data_block ||
        es->s_inodes_count < EXT2_ROOT_INO ||
        !es->s_blocks_per_group || es->s_blocks_per_group > block_size * 8 ||
        !es->s_inodes_per_group || es->s_inodes_per_group > block_size * 8 ||
        inode_size < 128 || inode_size > block_size || block_size % inode_size)
        return OS_ERR_BAD_FORMAT;
    if ((uint64_t)es->s_blocks_count >
        sb->part->device.total_blocks / (block_size / sb->part->device.block_size))
        return OS_ERR_BAD_FORMAT;

    uint64_t data_blocks = (uint64_t)es->s_blocks_count - es->s_first_data_block;
    uint64_t groups = (data_blocks + es->s_blocks_per_group - 1) /
                      es->s_blocks_per_group;
    if (groups > UINT32_MAX / sizeof(ext2_group_desc_cache_t))
        return OS_ERR_BAD_FORMAT;
    return 0;
}

static int ext2_load_group_descs(struct super_block *sb)
{
    ext2_fs_info_t *fsi = sb->private_data;
    struct ext2_super_block *es = &fsi->es;
    uint32_t block_size = fsi->block_size;
    uint32_t total_groups = ((uint64_t)es->s_blocks_count - es->s_first_data_block +
                             es->s_blocks_per_group - 1) / es->s_blocks_per_group;
    fsi->group_count = total_groups;
    fsi->group_descs = kmalloc(total_groups * sizeof(ext2_group_desc_cache_t));
    if (!fsi->group_descs) return OS_ERR_NO_MEMORY;
    memset(fsi->group_descs, 0, total_groups * sizeof(ext2_group_desc_cache_t));

    // 块组描述符起始块号（块大小为1024时从块2开始，否则从块1开始）
    uint32_t first_desc_block = (block_size == 1024) ? 2 : 1;
    uint32_t descs_per_block = block_size / sizeof(struct ext2_group_desc);
    int error = OS_ERR_NO_MEMORY;
    uint8_t *block_buf = kmalloc(block_size);
    if (!block_buf)
        goto fail;

    for (uint32_t i = 0; i < total_groups; i++) {
        uint32_t block_idx = first_desc_block + i / descs_per_block;
        uint32_t offset = (i % descs_per_block) * sizeof(struct ext2_group_desc);
        if (i % descs_per_block == 0) {
            // 读取包含描述符的块
            if (ext2_rw_block(sb, block_idx, block_buf,true) < 0) {
                error = OS_ERR_IO;
                goto fail;
            }
        }
        struct ext2_group_desc *desc = (struct ext2_group_desc *)(block_buf + offset);
        fsi->group_descs[i].bg_block_bitmap = desc->bg_block_bitmap;
        fsi->group_descs[i].bg_inode_bitmap = desc->bg_inode_bitmap;
        fsi->group_descs[i].bg_inode_table = desc->bg_inode_table;
        fsi->group_descs[i].bg_free_blocks_count = desc->bg_free_blocks_count;
        fsi->group_descs[i].bg_free_inodes_count = desc->bg_free_inodes_count;
        fsi->group_descs[i].bg_used_dirs_count = desc->bg_used_dirs_count;
        mutex_init(&fsi->group_descs[i].block_lock);
        mutex_init(&fsi->group_descs[i].inode_lock);
        mutex_init(&fsi->group_descs[i].inode_table_lock);
        // 加载块位图
        fsi->group_descs[i].block_bitmap = kmalloc(fsi->block_size);
        if (!fsi->group_descs[i].block_bitmap)
            goto fail;
        if (ext2_rw_block(sb, desc->bg_block_bitmap,
                          fsi->group_descs[i].block_bitmap, true) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }
        // 加载inode位图
        fsi->group_descs[i].inode_bitmap = kmalloc(fsi->block_size);
        if (!fsi->group_descs[i].inode_bitmap)
            goto fail;
        if (ext2_rw_block(sb, desc->bg_inode_bitmap,
                          fsi->group_descs[i].inode_bitmap, true) < 0) {
            error = OS_ERR_IO;
            goto fail;
        }
    }
    kfree(block_buf);
    return 0;

fail:
    if (block_buf)
        kfree(block_buf);
    for (uint32_t g = 0; g < total_groups; g++) {
        if (fsi->group_descs[g].block_bitmap)
            kfree(fsi->group_descs[g].block_bitmap);
        if (fsi->group_descs[g].inode_bitmap)
            kfree(fsi->group_descs[g].inode_bitmap);
    }
    kfree(fsi->group_descs);
    fsi->group_descs = NULL;
    fsi->group_count = 0;
    return error;
}

static int ext2_alloc_block(struct super_block *sb)
{
    ext2_fs_info_t *fsi = sb->private_data;
    bool inconsistent = false;
    read_lock(&fsi->sync_gate);
    for (uint32_t g = 0; g < fsi->group_count; g++) {
        uint64_t group_start = (uint64_t)fsi->es.s_first_data_block +
                               (uint64_t)g * fsi->es.s_blocks_per_group;
        if (group_start >= fsi->es.s_blocks_count)
            break;
        uint32_t limit = fsi->es.s_blocks_count - group_start;
        if (limit > fsi->es.s_blocks_per_group)
            limit = fsi->es.s_blocks_per_group;
        if (limit > fsi->block_size * 8)
            limit = fsi->block_size * 8;
        ext2_group_desc_cache_t *gd = &fsi->group_descs[g];
        mutex_lock(&gd->block_lock);
        if (gd->bg_free_blocks_count == 0) {
            mutex_unlock(&gd->block_lock);
            continue;
        }
        uint8_t *bitmap = gd->block_bitmap;
        if (!bitmap) {
            inconsistent = true;
            mutex_unlock(&gd->block_lock);
            continue;
        }
        for (uint32_t i = 0; i < limit; i++) {
            if (!(bitmap[i/8] & (1 << (i%8)))) {
                bitmap[i/8] |= (1 << (i%8));
                gd->bg_free_blocks_count--;
                mutex_lock(&fsi->free_count_lock);
                fsi->es.s_free_blocks_count--;   // 更新超级块
                mutex_unlock(&fsi->free_count_lock);
                uint32_t bitmap_block = gd->bg_block_bitmap;
                if (ext2_rw_block(sb, bitmap_block, bitmap, false) < 0) {
                    bitmap[i/8] &= ~(1 << (i%8));
                    gd->bg_free_blocks_count++;
                    mutex_lock(&fsi->free_count_lock);
                    fsi->es.s_free_blocks_count++;
                    mutex_unlock(&fsi->free_count_lock);
                    mutex_unlock(&gd->block_lock);
                    read_unlock(&fsi->sync_gate);
                    return OS_ERR_IO;
                }
                uint32_t block = group_start + i;
                mutex_unlock(&gd->block_lock);
                read_unlock(&fsi->sync_gate);
                return block;
            }
        }
        inconsistent = true; /* Free count promised an entry, but bitmap had none. */
        mutex_unlock(&gd->block_lock);
    }
    read_unlock(&fsi->sync_gate);
    return inconsistent ? OS_ERR_BAD_FORMAT : OS_ERR_NO_SPACE;
}

static int ext2_free_block(struct super_block *sb, uint32_t block)
{
    ext2_fs_info_t *fsi = sb->private_data;
    if (block < fsi->es.s_first_data_block || block >= fsi->es.s_blocks_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t group = (block - fsi->es.s_first_data_block) / fsi->es.s_blocks_per_group;
    uint32_t group_start = group * fsi->es.s_blocks_per_group + fsi->es.s_first_data_block;
    uint32_t index = block - group_start;
    if (group >= fsi->group_count || index >= fsi->es.s_blocks_per_group)
        return OS_ERR_BAD_FORMAT;
    int ret = OS_ERR_BAD_FORMAT;
    read_lock(&fsi->sync_gate);
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];
    mutex_lock(&gd->block_lock);
    uint8_t *bitmap = gd->block_bitmap;
    if (bitmap && (bitmap[index/8] & (1 << (index%8)))) {
        bitmap[index/8] &= ~(1 << (index%8));
        gd->bg_free_blocks_count++;
        mutex_lock(&fsi->free_count_lock);
        fsi->es.s_free_blocks_count++; 
        mutex_unlock(&fsi->free_count_lock);
        uint32_t bitmap_block = gd->bg_block_bitmap;
        if (ext2_rw_block(sb, bitmap_block, bitmap,false) < 0) {
            bitmap[index/8] |= 1 << (index%8);
            gd->bg_free_blocks_count--;
            mutex_lock(&fsi->free_count_lock);
            fsi->es.s_free_blocks_count--;
            mutex_unlock(&fsi->free_count_lock);
            ret = OS_ERR_IO;
        } else {
            ret = 0;
        }
    }
    mutex_unlock(&gd->block_lock);
    read_unlock(&fsi->sync_gate);
    return ret;
}

static int ext2_alloc_inode(struct super_block *sb)
{
    ext2_fs_info_t *fsi = sb->private_data;
    bool inconsistent = false;
    read_lock(&fsi->sync_gate);

    for (uint32_t g = 0; g < fsi->group_count; g++) {
        uint64_t group_start = (uint64_t)g * fsi->es.s_inodes_per_group;
        if (group_start >= fsi->es.s_inodes_count)
            break;
        uint32_t limit = fsi->es.s_inodes_count - group_start;
        if (limit > fsi->es.s_inodes_per_group)
            limit = fsi->es.s_inodes_per_group;
        if (limit > fsi->block_size * 8)
            limit = fsi->block_size * 8;
        ext2_group_desc_cache_t *gd = &fsi->group_descs[g];
        mutex_lock(&gd->inode_lock);
        if (gd->bg_free_inodes_count == 0) {
            mutex_unlock(&gd->inode_lock);
            continue;
        }

        uint8_t *bitmap = gd->inode_bitmap;
        if (!bitmap) {
            inconsistent = true;
            mutex_unlock(&gd->inode_lock);
            continue;
        }
        for (uint32_t i = 0; i < limit; i++) {
            if (!(bitmap[i/8] & (1 << (i%8)))) {
                bitmap[i/8] |= (1 << (i%8));
                gd->bg_free_inodes_count--;
                mutex_lock(&fsi->free_count_lock);
                fsi->es.s_free_inodes_count--;
                mutex_unlock(&fsi->free_count_lock);

                uint32_t bitmap_block = gd->bg_inode_bitmap;
                if (ext2_rw_block(sb, bitmap_block, bitmap,false) < 0) {
                    bitmap[i/8] &= ~(1 << (i%8));
                    gd->bg_free_inodes_count++;
                    mutex_lock(&fsi->free_count_lock);
                    fsi->es.s_free_inodes_count++;
                    mutex_unlock(&fsi->free_count_lock);
                    mutex_unlock(&gd->inode_lock);
                    read_unlock(&fsi->sync_gate);
                    return OS_ERR_IO;
                }

                // inode 号从 1 开始
                uint32_t ino = group_start + i + 1;
                mutex_unlock(&gd->inode_lock);
                read_unlock(&fsi->sync_gate);
                return ino;
            }
        }
        inconsistent = true; /* Free count promised an inode, but bitmap had none. */
        mutex_unlock(&gd->inode_lock);
    }
    read_unlock(&fsi->sync_gate);
    return inconsistent ? OS_ERR_BAD_FORMAT : OS_ERR_NO_SPACE;
}

static int ext2_free_inode(struct super_block *sb, uint32_t ino)
{
    ext2_fs_info_t *fsi = sb->private_data;
    if (ino == 0 || ino > fsi->es.s_inodes_count)
        return OS_ERR_BAD_FORMAT;
    uint32_t group = (ino - 1) / fsi->es.s_inodes_per_group;
    uint32_t index = (ino - 1) % fsi->es.s_inodes_per_group;
    if (group >= fsi->group_count)
        return OS_ERR_BAD_FORMAT;

    int ret = OS_ERR_BAD_FORMAT;
    read_lock(&fsi->sync_gate);
    ext2_group_desc_cache_t *gd = &fsi->group_descs[group];
    mutex_lock(&gd->inode_lock);
    uint8_t *bitmap = gd->inode_bitmap;
    if (!bitmap) {
        mutex_unlock(&gd->inode_lock);
        read_unlock(&fsi->sync_gate);
        return OS_ERR_BAD_FORMAT;
    }
    if (bitmap[index/8] & (1 << (index%8))) {
        bitmap[index/8] &= ~(1 << (index%8));
        gd->bg_free_inodes_count++;
        mutex_lock(&fsi->free_count_lock);
        fsi->es.s_free_inodes_count++;
        mutex_unlock(&fsi->free_count_lock);
        uint32_t bitmap_block = gd->bg_inode_bitmap;
        if (ext2_rw_block(sb, bitmap_block, bitmap,false) < 0) {
            bitmap[index/8] |= 1 << (index%8);
            gd->bg_free_inodes_count--;
            mutex_lock(&fsi->free_count_lock);
            fsi->es.s_free_inodes_count--;
            mutex_unlock(&fsi->free_count_lock);
            ret = OS_ERR_IO;
        } else {
            ret = 0;
        }
    }
    mutex_unlock(&gd->inode_lock);
    read_unlock(&fsi->sync_gate);
    return ret;
}
