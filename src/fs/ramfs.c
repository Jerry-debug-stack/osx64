#include "fs/ramfs.h"
#include "fs/fcntl.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "lib/timer.h"
#include "view/view.h"
#include "fs/fsmod.h"
#include "const.h"

extern struct file_operations ramfs_file_ops;

static ramfs_node_t *ramfs_alloc_node(struct super_block *sb, int mode)
{
    ramfs_node_t *node = kmalloc(sizeof(ramfs_node_t));
    if (!node)
        return NULL;
    memset(node, 0, sizeof(ramfs_node_t));
    node->mode = mode;
    node->atime_sec = node->mtime_sec = node->ctime_sec = (int64_t)get_time();
    atomic_set(&node->link_count, 1);
    spin_lock_init(&node->lock);
    INIT_LIST_HEAD(&node->dir_entries);

    ramfs_sb_info_t *sbi = (ramfs_sb_info_t *)sb->private_data;
    spin_lock(&sbi->lock);
    node->ino = ++sbi->next_ino;
    list_add_tail(&node->hash_list, &sbi->node_list);
    spin_unlock(&sbi->lock);
    return node;
}

static ramfs_node_t *ramfs_find_node(struct super_block *sb, uint64_t ino)
{
    ramfs_sb_info_t *sbi = (ramfs_sb_info_t *)sb->private_data;
    ramfs_node_t *node;
    spin_lock(&sbi->lock);
    list_for_each_entry(node, &sbi->node_list, hash_list)
    {
        if (node->ino == ino) {
            spin_unlock(&sbi->lock);
            return node;
        }
    }
    spin_unlock(&sbi->lock);
    return NULL;
}

static void ramfs_discard_node(struct super_block *sb, ramfs_node_t *node)
{
    ramfs_sb_info_t *sbi = (ramfs_sb_info_t *)sb->private_data;
    spin_lock(&sbi->lock);
    list_del(&node->hash_list);
    spin_unlock(&sbi->lock);
    kfree(node);
}

static inode_t *ramfs_new_inode(super_block_t *sb, int mode);

static void ramfs_attach_inode(inode_t *inode, ramfs_node_t *node)
{
    ramfs_sb_info_t *sbi = inode->sb->private_data;
    inode->private_data = node;
    inode->ino = node->ino;
    inode->size = node->file_size;
    atomic_set(&inode->link_count, atomic_read(&node->link_count));
    spin_lock(&sbi->lock);
    node->inode_refs++;
    node->vfs_inode = inode;
    spin_unlock(&sbi->lock);
}

/* A hard-linked ramfs node is represented by one VFS inode shared by all
 * dentries naming it.  The node keeps its data and link count; the VFS inode
 * is only a cache. */
static bool ramfs_inode_try_get(inode_t *inode)
{
    int refs = atomic_read(&inode->refcount);
    while (refs > 0) {
        int old = atomic_cmpxchg(&inode->refcount, refs, refs + 1);
        if (old == refs)
            return true;
        refs = old;
    }
    return false;
}

static inode_t *ramfs_get_cached_inode(super_block_t *sb, ramfs_node_t *node)
{
    ramfs_sb_info_t *sbi = sb->private_data;
    inode_t *inode;

    spin_lock(&sbi->lock);
    inode = node->vfs_inode;
    if (inode && ramfs_inode_try_get(inode)) {
        spin_unlock(&sbi->lock);
        return inode;
    }
    /* A last put may have reached zero but not yet run ramfs_delete(). */
    if (inode)
        node->vfs_inode = NULL;
    spin_unlock(&sbi->lock);

    inode = ramfs_new_inode(sb, node->mode);
    if (!inode)
        return NULL;

    /* Initialize before publishing the cache pointer: a concurrent lookup
     * may observe node->vfs_inode as soon as it is visible. */
    inode->private_data = node;
    inode->ino = node->ino;
    inode->size = node->file_size;
    atomic_set(&inode->link_count, atomic_read(&node->link_count));

    spin_lock(&sbi->lock);
    if (node->vfs_inode) {
        inode_t *existing = node->vfs_inode;
        if (ramfs_inode_try_get(existing)) {
            spin_unlock(&sbi->lock);
            /* This provisional inode was never published or attached, so it
             * must not run the normal inode_put/delete path. */
            kfree(inode);
            return existing;
        }
        node->vfs_inode = NULL;
    }
    node->inode_refs++;
    node->vfs_inode = inode;
    spin_unlock(&sbi->lock);
    return inode;
}

static inode_t *ramfs_new_inode(super_block_t *sb, int mode)
{
    inode_t *inode = (inode_t *)kmalloc(sizeof(inode_t));
    if (!inode)
        return NULL;
    memset(inode, 0, sizeof(inode_t));
    inode->data_cache = NULL;
    inode->ino = (uint64_t)inode; // 简单用地址，或者使用 sb 分配的序号
    inode->mode = mode;
    inode->sb = sb;
    atomic_set(&inode->link_count, 1);
    atomic_set(&inode->refcount, 1);
    inode->inode_ops = &ramfs_inode_ops;
    inode->default_file_ops = &ramfs_file_ops;
    rwlock_init(&inode->i_meta_lock);
    mutex_init(&inode->i_data_lock);
    INIT_LIST_HEAD(&inode->lru_node);
    // 如果需要，可以加入超级块的 inode 列表
    return inode;
}

/* -------------------- 超级块操作 -------------------- */
static inode_t *ramfs_read_root_inode(super_block_t *sb, int *error)
{
    *error = OS_ERR_NO_MEMORY;
    ramfs_sb_info_t *sbi = kmalloc(sizeof(ramfs_sb_info_t));
    if (!sbi)
        return NULL;
    INIT_LIST_HEAD(&sbi->node_list);
    spin_lock_init(&sbi->lock);
    sbi->next_ino = 0;
    sb->private_data = sbi;

    // 创建根节点
    ramfs_node_t *root_node = ramfs_alloc_node(sb, S_IFDIR | 0755);
    if (!root_node)
        return NULL;

    // 创建根 VFS inode
    inode_t *root_inode = ramfs_new_inode(sb, S_IFDIR | 0755);
    if (!root_inode)
        return NULL;
    ramfs_attach_inode(root_inode, root_node);
    return root_inode;
}

static void ramfs_put_super(super_block_t *sb)
{
    ramfs_sb_info_t *sbi = (ramfs_sb_info_t *)sb->private_data;
    if (!sbi)
        return;
    ramfs_node_t *node, *tmp;
    list_for_each_entry_safe(node, tmp, &sbi->node_list, hash_list)
    {
        ramfs_dirent_t *entry, *next;
        list_for_each_entry_safe(entry, next, &node->dir_entries, list)
        {
            kfree(entry->name);
            kfree(entry);
        }
        if (node->data)
            kfree(node->data);
        kfree(node);
    }
    kfree(sbi);
    sb->private_data = NULL;
}

struct super_operations ramfs_super_ops = {
    .read_root_inode = ramfs_read_root_inode,
    .put_super = ramfs_put_super,
    // 其他操作暂不实现
};

/* -------------------- inode 操作 -------------------- */
static int ramfs_lookup(inode_t *dir, dentry_t *dentry)
{
    ramfs_node_t *dir_node = (ramfs_node_t *)dir->private_data;
    ramfs_dirent_t *de;
    ramfs_node_t *child_node;

    spin_lock(&dir_node->lock);
    list_for_each_entry(de, &dir_node->dir_entries, list)
    {
        if (strcmp(de->name, dentry->name) == 0) {
            child_node = ramfs_find_node(dir->sb, de->ino);
            spin_unlock(&dir_node->lock);
            if (!child_node)
                return OS_ERR_IO; // 异常

            inode_t *inode = ramfs_get_cached_inode(dir->sb, child_node);
            if (!inode)
                return OS_ERR_NO_MEMORY;
            dentry->inode = inode;
            dentry->in_mnt = dir->sb;
            return 0;
        }
    }
    spin_unlock(&dir_node->lock);
    return VFS_LOOKUP_MISSING;
}

static int ramfs_create(inode_t *dir, dentry_t *dentry, int mode)
{
    if (strlen(dentry->name) > MAX_NAME)
        return OS_ERR_TOO_LARGE;
    ramfs_node_t *dir_node = (ramfs_node_t *)dir->private_data;
    ramfs_node_t *child_node = ramfs_alloc_node(dir->sb, S_IFREG | mode);
    if (!child_node)
        return OS_ERR_NO_MEMORY;

    // 分配 VFS inode
    inode_t *inode = ramfs_new_inode(dir->sb, child_node->mode);
    if (!inode)
        goto fail_free_node;
    child_node->file_size = 0;

    // 创建目录项
    ramfs_dirent_t *de = kmalloc(sizeof(ramfs_dirent_t));
    if (!de)
        goto fail_free_inode;
    de->name = kstrdup(dentry->name);
    if (!de->name) {
        kfree(de);
        goto fail_free_inode;
    }
    de->ino = child_node->ino;

    ramfs_attach_inode(inode, child_node);
    spin_lock(&dir_node->lock);
    de->cookie = dir_node->next_dir_cookie++;
    list_add_tail(&de->list, &dir_node->dir_entries);
    spin_unlock(&dir_node->lock);

    dentry->inode = inode;
    return 0;

fail_free_inode:
    kfree(inode);
fail_free_node:
    ramfs_discard_node(dir->sb, child_node);
    return OS_ERR_NO_MEMORY;
}

static int ramfs_mknod(inode_t *dir, dentry_t *dentry, int mode, UNUSED uint32_t rdev)
{
    if (!dir || !dentry || (mode & S_IFMT) != S_IFIFO)
        return OS_ERR_UNSUPPORTED;
    if (strlen(dentry->name) > MAX_NAME)
        return OS_ERR_TOO_LARGE;

    ramfs_node_t *dir_node = dir->private_data;
    ramfs_node_t *child_node = ramfs_alloc_node(dir->sb, S_IFIFO | (mode & 07777));
    if (!child_node)
        return OS_ERR_NO_MEMORY;
    inode_t *inode = ramfs_new_inode(dir->sb, child_node->mode);
    if (!inode)
        goto fail_node;

    ramfs_dirent_t *de = kmalloc(sizeof(*de));
    if (!de)
        goto fail_inode;
    de->name = kstrdup(dentry->name);
    if (!de->name) {
        kfree(de);
        goto fail_inode;
    }
    de->ino = child_node->ino;

    ramfs_attach_inode(inode, child_node);
    spin_lock(&dir_node->lock);
    de->cookie = dir_node->next_dir_cookie++;
    list_add_tail(&de->list, &dir_node->dir_entries);
    spin_unlock(&dir_node->lock);
    dentry->inode = inode;
    return 0;

fail_inode:
    kfree(inode);
fail_node:
    ramfs_discard_node(dir->sb, child_node);
    return OS_ERR_NO_MEMORY;
}

static int ramfs_symlink(inode_t *dir, dentry_t *dentry, const char *target)
{
    if (!dir || !dentry || !target || !target[0])
        return OS_ERR_INVALID;
    if (strlen(dentry->name) > MAX_NAME || strlen(target) > USER_PATH_MAX_BYTES)
        return OS_ERR_TOO_LARGE;

    ramfs_node_t *dir_node = dir->private_data;
    ramfs_node_t *child_node = ramfs_alloc_node(dir->sb, S_IFLNK | 0777);
    if (!child_node)
        return OS_ERR_NO_MEMORY;
    child_node->data = kstrdup(target);
    if (!child_node->data)
        goto fail_free_node;
    child_node->data_size = strlen(target) + 1;
    child_node->file_size = strlen(target);

    inode_t *inode = ramfs_new_inode(dir->sb, child_node->mode);
    if (!inode)
        goto fail_free_data;

    ramfs_dirent_t *de = kmalloc(sizeof(*de));
    if (!de)
        goto fail_free_inode;
    de->name = kstrdup(dentry->name);
    if (!de->name) {
        kfree(de);
        goto fail_free_inode;
    }
    de->ino = child_node->ino;

    ramfs_attach_inode(inode, child_node);
    spin_lock(&dir_node->lock);
    de->cookie = dir_node->next_dir_cookie++;
    list_add_tail(&de->list, &dir_node->dir_entries);
    spin_unlock(&dir_node->lock);
    dentry->inode = inode;
    return 0;

fail_free_inode:
    kfree(inode);
fail_free_data:
    kfree(child_node->data);
    child_node->data = NULL;
fail_free_node:
    ramfs_discard_node(dir->sb, child_node);
    return OS_ERR_NO_MEMORY;
}

static ssize_t ramfs_readlink(inode_t *inode, char *buf, size_t size)
{
    if (!inode || (inode->mode & S_IFMT) != S_IFLNK || !buf)
        return OS_ERR_INVALID;
    ramfs_node_t *node = inode->private_data;
    if (!node || node->file_size > node->data_size || !node->data)
        return OS_ERR_BAD_FORMAT;
    size_t length = node->file_size;
    if (length > size)
        length = size;
    memcpy(buf, node->data, length);
    return (ssize_t)length;
}

static int ramfs_mkdir(inode_t *dir, dentry_t *dentry, int mode)
{
    if (strlen(dentry->name) > MAX_NAME)
        return OS_ERR_TOO_LARGE;
    ramfs_node_t *dir_node = (ramfs_node_t *)dir->private_data;
    ramfs_node_t *child_node;
    inode_t *inode;
    ramfs_dirent_t *de;

    // 1. 分配内部节点
    child_node = ramfs_alloc_node(dir->sb, S_IFDIR | (mode & 0777));
    if (!child_node)
        return OS_ERR_NO_MEMORY;

    // 2. 分配 VFS inode
    inode = ramfs_new_inode(dir->sb, S_IFDIR | (mode & 0777));
    if (!inode)
        goto fail_free_node;

    // 3. 关联
    child_node->file_size = 0;

    // 4. 创建目录项（用于父目录）
    de = kmalloc(sizeof(ramfs_dirent_t));
    if (!de)
        goto fail_free_inode;
    de->name = kstrdup(dentry->name);
    if (!de->name) {
        kfree(de);
        goto fail_free_inode;
    }
    de->ino = child_node->ino;

    // 5. 将目录项加入父目录的内部链表
    ramfs_attach_inode(inode, child_node);
    spin_lock(&dir_node->lock);
    de->cookie = dir_node->next_dir_cookie++;
    list_add_tail(&de->list, &dir_node->dir_entries);
    spin_unlock(&dir_node->lock);

    // 6. 关联 dentry
    dentry->inode = inode;

    return 0;

fail_free_inode:
    kfree(inode);
fail_free_node:
    ramfs_discard_node(dir->sb, child_node);
    return OS_ERR_NO_MEMORY;
}

static int ramfs_unlink(inode_t *dir, dentry_t *dentry)
{
    ramfs_node_t *dir_node = (ramfs_node_t *)dir->private_data;
    ramfs_node_t *child_node = (ramfs_node_t *)dentry->inode->private_data;
    ramfs_dirent_t *de;
    ramfs_dirent_t *removed = NULL;

    spin_lock(&dir_node->lock);
    list_for_each_entry(de, &dir_node->dir_entries, list)
    {
        if (strcmp(de->name, dentry->name) == 0) {
            if (de->ino == child_node->ino) {
                list_del_init(&de->list);
                removed = de;
            }
            break;
        }
    }
    spin_unlock(&dir_node->lock);

    if (!removed)
        return OS_ERR_IO;
    if (atomic_read(&child_node->link_count) <= 0)
        return OS_ERR_BAD_FORMAT;

    /* The namespace writer has detached this entry; release memory unlocked. */
    kfree(removed->name);
    kfree(removed);
    atomic_dec(&child_node->link_count);
    // VFS inode 的 link_count 由 VFS 在 unlink 后减少
    return 0;
}

static int ramfs_rmdir(inode_t *dir, dentry_t *dentry)
{
    ramfs_node_t *dir_node = (ramfs_node_t *)dir->private_data;
    ramfs_node_t *child_node = (ramfs_node_t *)dentry->inode->private_data;
    ramfs_dirent_t *de;
    ramfs_dirent_t *removed = NULL;

    spin_lock(&child_node->lock);
    if (!list_empty(&child_node->dir_entries)) {
        spin_unlock(&child_node->lock);
        return OS_ERR_NOT_EMPTY;
    }
    spin_unlock(&child_node->lock);

    // 在父目录的目录项链表中查找并删除对应项
    spin_lock(&dir_node->lock);
    list_for_each_entry(de, &dir_node->dir_entries, list)
    {
        if (strcmp(de->name, dentry->name) == 0) {
            if (de->ino == child_node->ino) {
                list_del_init(&de->list);
                removed = de;
            }
            break;
        }
    }
    spin_unlock(&dir_node->lock);

    if (!removed)
        return OS_ERR_IO; // 理论上不应发生

    kfree(removed->name);
    kfree(removed);
    // VFS 销毁最后一个 inode 引用时，由 ramfs_delete 释放内部节点。
    atomic_dec(&child_node->link_count);

    return 0;
}

static int ramfs_reserve(ramfs_node_t *ri, size_t needed)
{
    if (ri->file_size > ri->data_size || ri->data_size > UINT32_MAX || (ri->data_size && !ri->data))
        return OS_ERR_BAD_FORMAT;
    if (needed > UINT32_MAX)
        return OS_ERR_TOO_LARGE;
    if (needed <= ri->data_size)
        return 0;

    size_t capacity = ri->data_size ? ri->data_size : 64;
    while (capacity < needed) {
        if (capacity > UINT32_MAX / 2) {
            capacity = needed;
            break;
        }
        capacity *= 2;
    }
    char *data = kmalloc(capacity);
    if (!data)
        return OS_ERR_NO_MEMORY;
    if (ri->file_size)
        memcpy(data, ri->data, ri->file_size);
    memset(data + ri->file_size, 0, capacity - ri->file_size);
    if (ri->data)
        kfree(ri->data);
    ri->data = data;
    ri->data_size = capacity;
    return 0;
}

static int ramfs_setattr(inode_t *inode, struct iattr *attr)
{
    ramfs_node_t *ri = inode->private_data;
    if (attr->ia_valid & ATTR_MODE) {
        uint32_t mode = (inode->mode & S_IFMT) | (attr->ia_mode & 07777);
        inode->mode = mode;
        ri->mode = mode;
    }
    if (attr->ia_valid & (ATTR_ATIME | ATTR_MTIME)) {
        if (attr->ia_valid & ATTR_ATIME)
            ri->atime_sec = attr->ia_atime_sec;
        if (attr->ia_valid & ATTR_MTIME)
            ri->mtime_sec = attr->ia_mtime_sec;
        ri->ctime_sec = (int64_t)get_time();
    }
    if (attr->ia_valid & ATTR_SIZE) {
        loff_t new_size = attr->ia_size;
        if (new_size < 0)
            return OS_ERR_INVALID;
        if ((uint64_t)new_size > UINT32_MAX)
            return OS_ERR_TOO_LARGE;
        if (ri->file_size > ri->data_size || ri->data_size > UINT32_MAX ||
            (ri->data_size && !ri->data))
            return OS_ERR_BAD_FORMAT;
        if (new_size == 0) {
            if (ri->data)
                kfree(ri->data);
            ri->data = NULL;
            ri->data_size = 0;
        } else if ((uint64_t)new_size > ri->file_size) {
            int result = ramfs_reserve(ri, new_size);
            if (result < 0)
                return result;
            memset((char *)ri->data + ri->file_size, 0, new_size - ri->file_size);
        } else if ((uint64_t)new_size < ri->file_size) {
            memset((char *)ri->data + new_size, 0, ri->file_size - new_size);
            if (ri->data_size > 64 && (size_t)new_size <= ri->data_size / 4) {
                size_t capacity = 64;
                while (capacity < (size_t)new_size)
                    capacity *= 2;
                char *data = kmalloc(capacity);
                if (data) {
                    memcpy(data, ri->data, new_size);
                    memset(data + new_size, 0, capacity - new_size);
                    kfree(ri->data);
                    ri->data = data;
                    ri->data_size = capacity;
                }
            }
        }
        ri->file_size = new_size;
        inode->size = new_size;
    }
    return 0;
}

static int ramfs_delete(inode_t *inode)
{
    if (atomic_read(&inode->refcount) == 0) {
        ramfs_sb_info_t *sbi = (ramfs_sb_info_t *)inode->sb->private_data;
        ramfs_node_t *child_node = (ramfs_node_t *)inode->private_data;
        if (!child_node) {
            /* Never dereference a NULL private_data; inode_put() owns the
             * final kfree of the inode. */
            return 0;
        }
        spin_lock(&sbi->lock);
        child_node->inode_refs--;
        if (child_node->vfs_inode == inode)
            child_node->vfs_inode = NULL;
        // 目录项或另一个 VFS inode 仍引用节点时，保留底层数据。
        bool free_node = child_node->inode_refs == 0 && atomic_read(&child_node->link_count) == 0;
        if (free_node)
            list_del(&child_node->hash_list);
        spin_unlock(&sbi->lock);
        if (free_node) {
            if (child_node->data)
                kfree(child_node->data);
            kfree(child_node);
        }
    }
    return 0;
}

static int ramfs_link(inode_t *dir, inode_t *target, const char *name)
{
    if (!dir || !target || !name || !name[0] || strlen(name) > MAX_NAME)
        return OS_ERR_INVALID;
    if (S_ISDIR(target->mode))
        return OS_ERR_NOT_PERMITTED;

    ramfs_node_t *dir_node = dir->private_data;
    ramfs_node_t *target_node = target->private_data;
    if (!dir_node || !target_node)
        return OS_ERR_BAD_FORMAT;

    ramfs_dirent_t *entry = kmalloc(sizeof(*entry));
    if (!entry)
        return OS_ERR_NO_MEMORY;
    entry->name = kstrdup(name);
    if (!entry->name) {
        kfree(entry);
        return OS_ERR_NO_MEMORY;
    }
    entry->ino = target_node->ino;

    spin_lock(&dir_node->lock);
    if (atomic_read(&target_node->link_count) >= INT32_MAX) {
        spin_unlock(&dir_node->lock);
        kfree(entry->name);
        kfree(entry);
        return OS_ERR_TOO_MANY_LINKS;
    }
    ramfs_dirent_t *existing;
    list_for_each_entry(existing, &dir_node->dir_entries, list)
    {
        if (strcmp(existing->name, name) == 0) {
            spin_unlock(&dir_node->lock);
            kfree(entry->name);
            kfree(entry);
            return OS_ERR_EXISTS;
        }
    }
    entry->cookie = dir_node->next_dir_cookie++;
    list_add_tail(&entry->list, &dir_node->dir_entries);
    atomic_inc(&target_node->link_count);
    spin_unlock(&dir_node->lock);
    return 0;
}

static int ramfs_rename(inode_t *old_dir, dentry_t *old_dentry, inode_t *new_dir,
                        const char *new_name)
{
    if (strlen(new_name) > MAX_NAME)
        return OS_ERR_TOO_LARGE;
    if (!old_dentry->inode || !old_dentry->inode->private_data)
        return OS_ERR_BAD_FORMAT;
    ramfs_node_t *old_dir_node = (ramfs_node_t *)old_dir->private_data;
    ramfs_node_t *new_dir_node = (ramfs_node_t *)new_dir->private_data;
    ramfs_node_t *source_node = (ramfs_node_t *)old_dentry->inode->private_data;
    int same_name = old_dir == new_dir && strcmp(old_dentry->name, new_name) == 0;
    char *replacement = same_name ? NULL : kstrdup(new_name);
    if (!same_name && !replacement)
        return OS_ERR_NO_MEMORY;

    ramfs_node_t *first = old_dir_node;
    ramfs_node_t *second = new_dir_node;
    if ((uintptr_t)first > (uintptr_t)second) {
        first = new_dir_node;
        second = old_dir_node;
    }
    spin_lock(&first->lock);
    if (second != first)
        spin_lock(&second->lock);

    ramfs_dirent_t *de;
    list_for_each_entry(de, &old_dir_node->dir_entries, list)
    {
        if (strcmp(de->name, old_dentry->name) == 0 && de->ino == source_node->ino) {
            if (same_name) {
                if (second != first)
                    spin_unlock(&second->lock);
                spin_unlock(&first->lock);
                return 0;
            }
            char *old_name = de->name;
            de->name = replacement;
            if (old_dir_node != new_dir_node) {
                de->cookie = new_dir_node->next_dir_cookie++;
                list_move_tail(&de->list, &new_dir_node->dir_entries);
            }
            if (second != first)
                spin_unlock(&second->lock);
            spin_unlock(&first->lock);
            kfree(old_name);
            return 0;
        }
    }
    if (second != first)
        spin_unlock(&second->lock);
    spin_unlock(&first->lock);
    if (replacement)
        kfree(replacement);
    return OS_ERR_NOT_FOUND;
}

struct inode_operations ramfs_inode_ops = {.lookup = ramfs_lookup,
                                           .create = ramfs_create,
                                           .mkdir = ramfs_mkdir,
                                           .mknod = ramfs_mknod,
                                           .rmdir = ramfs_rmdir,
                                           .unlink = ramfs_unlink,
                                           .link = ramfs_link,
                                           .symlink = ramfs_symlink,
                                           .readlink = ramfs_readlink,
                                           .delete = ramfs_delete,
                                           .setattr = ramfs_setattr,
                                           .rename = ramfs_rename};

static int ramfs_open(UNUSED inode_t *inode, UNUSED file_t *file)
{
    return 0;
}

static int ramfs_release(UNUSED inode_t *inode, UNUSED file_t *file)
{
    return 0;
}

static ssize_t ramfs_read(file_t *file, char *buf, size_t len, loff_t *ppos)
{
    inode_t *inode = file->inode;
    if (!S_ISREG(inode->mode))
        return S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;

    ramfs_node_t *ri = inode->private_data;
    loff_t pos = *ppos;
    if (pos < 0)
        return OS_ERR_INVALID;
    if (inode->size != ri->file_size || ri->file_size > ri->data_size)
        return OS_ERR_BAD_FORMAT;
    if (pos >= (loff_t)inode->size)
        return 0;
    if (!ri->data || (uint64_t)pos >= ri->data_size)
        return OS_ERR_BAD_FORMAT;
    if (len > inode->size - pos)
        len = inode->size - pos;
    if (len > ri->data_size - pos)
        return OS_ERR_BAD_FORMAT;

    memcpy(buf, (char *)ri->data + pos, len);
    *ppos = pos + len;
    return len;
}

static ssize_t ramfs_write(file_t *file, const char __user *buf, size_t len, loff_t *ppos)
{
    inode_t *inode = file->inode;
    if (!S_ISREG(inode->mode))
        return S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;

    ramfs_node_t *ri = inode->private_data;
    if (len == 0)
        return 0;
    loff_t pos = *ppos;
    if (pos < 0)
        return OS_ERR_INVALID;
    if ((uint64_t)pos > UINT32_MAX || len > UINT32_MAX - (uint64_t)pos)
        return OS_ERR_TOO_LARGE;
    size_t new_size = (size_t)pos + len;
    int result = ramfs_reserve(ri, new_size);
    if (result < 0)
        return result;

    if ((uint64_t)pos > ri->file_size)
        memset((char *)ri->data + ri->file_size, 0, pos - ri->file_size);
    memcpy((char *)ri->data + pos, (char *)buf, len);
    if (new_size > ri->file_size)
        ri->file_size = new_size;
    inode->size = ri->file_size;
    *ppos = pos + len;
    return len;
}

static int ramfs_fsync(UNUSED struct file *file)
{
    return 0;
}

static int ramfs_readdir(struct file *file, struct dirent *dirp, unsigned int count)
{
    inode_t *inode = file->inode;
    unsigned int reclen;

    _Alignas(struct dirent) char buf[sizeof(struct dirent) + MAX_NAME + 1] = {0};
    struct dirent *ud = (void *)buf;
    ramfs_node_t *dir_node = (ramfs_node_t *)inode->private_data;
    super_block_t *sb = inode->sb;

    uint64_t cookie = 0;
    bool found = false;
    ramfs_dirent_t *de;
    uint64_t child_ino;

    spin_lock(&dir_node->lock);
    list_for_each_entry(de, &dir_node->dir_entries, list)
    {
        if (de->cookie >= (uint64_t)file->pos) {
            size_t name_len = strlen(de->name);
            if (name_len > MAX_NAME) {
                spin_unlock(&dir_node->lock);
                return OS_ERR_BAD_FORMAT;
            }
            reclen = sizeof(struct dirent) + name_len + 1;
            if (reclen > count) {
                spin_unlock(&dir_node->lock);
                return OS_ERR_INVALID;
            }
            child_ino = de->ino;
            cookie = de->cookie;
            strcpy(ud->d_name, de->name);
            found = true;
            break;
        }
    }
    spin_unlock(&dir_node->lock);
    if (!found)
        return 0;

    // 根据子节点 inode 号获取节点，以确定文件类型
    ramfs_node_t *child_node = ramfs_find_node(sb, child_ino);
    if (!child_node) {
        return OS_ERR_IO;
    }

    ud->d_ino = child_ino;
    if (S_ISDIR(child_node->mode))
        ud->d_type = DT_DIR;
    else if (S_ISREG(child_node->mode))
        ud->d_type = DT_REG;
    else if (S_ISLNK(child_node->mode))
        ud->d_type = DT_LNK;
    else if (S_ISFIFO(child_node->mode))
        ud->d_type = DT_FIFO;
    else
        ud->d_type = DT_UNKNOWN;

    ud->d_reclen = reclen;
    memcpy(dirp, ud, reclen);

    file->pos = cookie + 1;
    return reclen;
}

struct file_operations ramfs_file_ops = {.open = ramfs_open,
                                         .release = ramfs_release,
                                         .read = ramfs_read,
                                         .write = ramfs_write,
                                         .fsync = ramfs_fsync,
                                         .readdir = ramfs_readdir};
