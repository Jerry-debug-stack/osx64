#include "mm/mm.h"
#include "mm/mmap.h"
#include "fs/fs.h"
#include "fs/locks.h"
#include "fs/file_cache.h"
#include "fs/block_cache.h"
#include "uconst.h"
#include "uutf8.h"
#include "fs/block.h"
#include "fs/fsmod.h"
#include "lib/string.h"
#include "lib/klog.h"
#include "lib/timer.h"
#include "view/view.h"
#include "const.h"
#include "task.h"
#include "fs/fcntl.h"

#include "fs/ramfs.h"
#include "fs/devfs.h"
#include "fs/sysfs.h"
#include "fs/ext2.h"
#include "fs/fat32.h"
#include "fs/pty.h"
#include "fs/pipe.h"

void init_block(void);
void poll_init(void);


static inline void init_vfs_mgr(void);
static inline void mount_root_ramfs(void);
static int __vfs_mount_locked(partition_t *part, const char *target_path, int fstype);

static inline void dentry_free(dentry_t *dentry);

static void dentry_cache_task(void);
static uint8_t mount_fs(super_block_t *sb);

static ssize_t null_read(UNUSED file_t *file, UNUSED char *buf,
                         UNUSED size_t len, UNUSED int64_t *off)
{
    return 0;
}

static ssize_t null_write(UNUSED file_t *file, UNUSED const char *buf,
                          size_t len, UNUSED int64_t *off)
{
    return len;
}

static file_operations_t null_file_ops = {
    .read = null_read,
    .write = null_write,
};

/*
 * Contract: the caller holds mount_lock for read until this function returns.
 * vfs_open() may take namespace_lock internally. On success the file owns one
 * reference to its dentry's super_block; vfs_close() releases it. This mount
 * lock keeps dentry->in_mnt alive across the namespace unlock below.
 */
static struct file *vfs_open(const char *path, int flags, int mode, int *error);
static struct file *vfs_open_at(dentry_t *start, const char *path, int flags, int mode, int *error);
static int vfs_fsync_file(file_t *file);
ssize_t vfs_read(struct file *file, char *buf, size_t count);
ssize_t vfs_write(struct file *file, const char *buf, size_t count);

static bool vfs_backing_disk_unavailable(const super_block_t *sb)
{
    return sb && sb->part && sb->part->parent &&
           __atomic_load_n(&sb->part->parent->state, __ATOMIC_ACQUIRE) !=
               BLOCK_ONLINE;
}

int vfs_close(struct file *file);

vfs_manager_t vfs_mgr;
char rootuuid[37] = "?";
static uint64_t devfs_next_ino = 2;
static dentry_t *task_root(void)
{
    pcb_t *current = get_current();
    return current && current->root ? current->root : vfs_mgr.root;
}


void init_fs_mem(void){
    poll_init();
    init_block();
    block_cache_init();
    (void)locks_init();
    (void)file_cache_init();
    init_vfs_mgr();
    kernel_thread_link_init("klog-notify", klog_notify_worker, NULL);
    kernel_thread_link_init("fs_cache",dentry_cache_task,NULL);
    kernel_thread_link_init("block-cache", block_cache_worker, NULL);
}

static inline void init_vfs_mgr(void){
    spin_list_init(&vfs_mgr.inode_list);
    spin_list_init(&vfs_mgr.mount_list);
    spin_list_init(&vfs_mgr.dentry_cache_list);
    atomic_set(&vfs_mgr.dentry_cache_num,0);
    rwlock_init(&vfs_mgr.namespace_lock);
    rwlock_init(&vfs_mgr.mount_lock);
    
    mount_root_ramfs();
    sys_mkdir("/dev",0755);
    if (__vfs_mount_locked(NULL,"/dev",FS_TYPE_DEVFS)){
        wb_printf("[  KERNEL PANIC  ] devfs not mounted!\n");
        halt();
    }
    if (devfs_chr_register("null", 0666, &null_file_ops, NULL,
                           DENTRY_CHARACTER_DEV, false) != 0)
        halt();
    if (klog_dev_init() != 0)
        halt();
    sys_mkdir("/sys",0755);
    if (__vfs_mount_locked(NULL, "/sys", FS_TYPE_SYSFS) ||
        sysfs_populate_boot_info()) {
        wb_printf("[  KERNEL PANIC  ] sysfs initialization failed!\n");
        halt();
    }
    sys_mkdir("/mnt",0755);
    sys_mkdir("/boot",0755);
    sys_mkdir("/run",0755);
    sys_mkdir("/run/os",0755);
    /* Conventional writable temp directory for tmpfile()/mkstemp(). */
    (void)sys_mkdir("/tmp", 0777);
    sys_mkdir("/persist",0755);
    sys_mkdir("/usr",0755);
    sys_mkdir("/usr/lib",0755);

}

static inline void mount_root_ramfs(void)
{
    super_block_t *sb;
    inode_t *root_inode;
    dentry_t *root_dentry;
    int root_error = OS_ERR_UNCLASSIFIED;
    sb = super_block_create(NULL, FS_TYPE_RAMFS);
    if (!sb)
        goto failed;
    if (mount_fs(sb) != 0)
        goto failed;
    if (!sb->super_ops || !sb->super_ops->read_root_inode)
        goto failed;
    root_inode = sb->super_ops->read_root_inode(sb, &root_error);
    if (!root_inode)
        goto failed;
    root_dentry = dentry_create("/", root_inode);
    if (!root_dentry)
        goto failed;
    /* The dentry owns the inode; release read_root_inode's initial reference. */
    inode_put(root_inode);
    root_dentry->in_mnt = sb;
    sb_get(sb);
    dentry_get(root_dentry);
    vfs_mgr.root = root_dentry;
    wb_printf("[  VFS  ] Ramfs mounted as root (root ino=%d)\n",
              root_dentry->inode->ino);
    return;
failed:
    wb_printf("[  KERNEL PANIC  ] mount_root_ramfs: failed \n");
    halt();
}

#define VFS_MAX_SYMLINKS 16

static bool dentry_within_root(dentry_t *dentry, dentry_t *root)
{
    /* Walk parents, crossing a mount root through its mountpoint. */
    for (unsigned int depth = 0; dentry && depth < 4096; depth++) {
        if (dentry == root)
            return true;
        if (dentry->parent) {
            dentry = dentry->parent;
        } else if (dentry->in_mnt && dentry->in_mnt->mountpoint) {
            dentry = dentry->in_mnt->mountpoint;
        } else {
            break;
        }
    }
    return false;
}

static int vfs_validate_path(const char *path)
{
    if (!path || !path[0]) return OS_ERR_INVALID;
    size_t len = strlen(path);
    /* PATH_MAX includes the terminating NUL. */
    if (len >= USER_PATH_MAX_BYTES) return OS_ERR_NAME_TOO_LONG;
    if (!os_utf8_valid(path, len)) return OS_ERR_INVALID_ENCODING;
    size_t component = 0;
    for (size_t i = 0; i <= len; i++) {
        if (path[i] == '/' || path[i] == '\0') {
            if (component > MAX_NAME) return OS_ERR_NAME_TOO_LONG;
            component = 0;
        } else {
            component++;
        }
    }
    return 0;
}

static dentry_t *vfs_lookup_result_locked_ex(dentry_t *start,
                                             const char *target_path,
                                             bool follow_final,
                                             unsigned int symlink_depth,
                                             int *result)
{
    *result = OS_ERR_INVALID;
    *result = vfs_validate_path(target_path);
    if (*result < 0) return NULL;

    bool trailing_slash = target_path[strlen(target_path) - 1] == '/';
    char *work = kstrdup(target_path);
    if (!work) {
        *result = OS_ERR_NO_MEMORY;
        return NULL;
    }

    dentry_t *current;
    if (target_path[0] == '/')
        current = task_root();
    else
        current = start ? start : task_root();
    dentry_get(current);

    char *cursor = work;
    for (;;) {
        while (*cursor == '/')
            cursor++;
        if (*cursor == '\0')
            break;

        char *name = cursor;
        while (*cursor && *cursor != '/')
            cursor++;
        if (*cursor == '/') {
            *cursor = '\0';
            cursor++;
        }
        while (*cursor == '/')
            cursor++;
        bool more = *cursor != '\0';

        if (strcmp(name, ".") == 0) {
            if (more && (!current->inode || !S_ISDIR(current->inode->mode))) {
                *result = OS_ERR_NOT_DIR;
                goto fail;
            }
            continue;
        }
        if (strcmp(name, "..") == 0) {
            dentry_t *root = task_root();
            dentry_t *next;
            if (current == root) {
                next = current;
            } else {
                if (current->in_mnt && current == current->in_mnt->root) {
                    if (current->in_mnt->mountpoint) {
                        next = current->in_mnt->mountpoint->parent;
                        if (!next)
                            next = current;
                    } else {
                        next = current;
                    }
                } else {
                    next = current->parent ? current->parent : current;
                }
                if (!dentry_within_root(next, root))
                    next = root;
            }
            dentry_get(next);
            dentry_put(current);
            current = next;
            if (more && (!current->inode || !S_ISDIR(current->inode->mode))) {
                *result = OS_ERR_NOT_DIR;
                goto fail;
            }
            continue;
        }

        if (!current->inode || !S_ISDIR(current->inode->mode)) {
            *result = OS_ERR_NOT_DIR;
            goto fail;
        }

        dentry_t *next = NULL;
        struct list_head *pos;
        read_lock(&current->inode->i_meta_lock);
        list_for_each(pos, &current->child_list) {
            dentry_t *child = container_of(pos, dentry_t, child_list_item);
            if (strcmp(child->name, name) == 0) {
                next = child;
                dentry_get(next);
                break;
            }
        }
        read_unlock(&current->inode->i_meta_lock);

        if (!next) {
            if (!current->inode->inode_ops ||
                !current->inode->inode_ops->lookup) {
                *result = VFS_LOOKUP_MISSING;
                goto fail;
            }
            dentry_t *tmp = dentry_create(name, NULL);
            if (!tmp) {
                *result = OS_ERR_NO_MEMORY;
                goto fail;
            }
            int err = current->inode->inode_ops->lookup(current->inode, tmp);
            if (err != 0) {
                dentry_delete(tmp);
                *result = err;
                goto fail;
            }
            write_lock(&current->inode->i_meta_lock);
            list_for_each(pos, &current->child_list) {
                dentry_t *child = container_of(pos, dentry_t, child_list_item);
                if (strcmp(child->name, name) == 0) {
                    next = child;
                    dentry_get(next);
                    dentry_delete(tmp);
                    goto inserted;
                }
            }
            next = tmp;
            dentry_get(current);
            tmp->parent = current;
            list_add_tail(&tmp->child_list_item, &current->child_list);
inserted:
            write_unlock(&current->inode->i_meta_lock);
        }

        if ((next->flags & DENTRY_FLAG_MOUNTPOINT) && next->mounted_here) {
            dentry_t *mnt_root = next->mounted_here->root;
            if (mnt_root) {
                dentry_get(mnt_root);
                dentry_put(next);
                next = mnt_root;
            }
        }

        if (next->inode &&
            (next->inode->mode & S_IFMT) == S_IFLNK) {
            bool final = !more;
            if (final && !follow_final && !trailing_slash) {
                dentry_put(current);
                current = next;
                break;
            }
            if (symlink_depth >= VFS_MAX_SYMLINKS ||
                !next->inode->inode_ops ||
                !next->inode->inode_ops->readlink) {
                dentry_put(next);
                *result = OS_ERR_SYMLINK_LOOP;
                goto fail;
            }

            /* A symlink target can be up to PATH_MAX.  Keep it on the heap:
             * kernel stacks are small and symlink resolution is recursive. */
            char *target = kmalloc(USER_PATH_MAX_BYTES + 1);
            if (!target) {
                dentry_put(next);
                *result = OS_ERR_NO_MEMORY;
                goto fail;
            }
            ssize_t target_len = next->inode->inode_ops->readlink(
                next->inode, target, USER_PATH_MAX_BYTES);
            if (target_len < 0) {
                kfree(target);
                dentry_put(next);
                *result = (int)target_len;
                goto fail;
            }
            if ((size_t)target_len > USER_PATH_MAX_BYTES) {
                kfree(target);
                dentry_put(next);
                *result = OS_ERR_TOO_LARGE;
                goto fail;
            }
            target[target_len] = '\0';
            if (target_len == 0) {
                kfree(target);
                dentry_put(next);
                *result = OS_ERR_NOT_FOUND;
                goto fail;
            }

            size_t remain_len = strlen(cursor);
            size_t combined_len = (size_t)target_len + remain_len + 2;
            if (combined_len > USER_PATH_MAX_BYTES + 1) {
                kfree(target);
                dentry_put(next);
                *result = OS_ERR_TOO_LARGE;
                goto fail;
            }
            char *combined = kmalloc(combined_len);
            if (!combined) {
                kfree(target);
                dentry_put(next);
                *result = OS_ERR_NO_MEMORY;
                goto fail;
            }
            memcpy(combined, target, (size_t)target_len);
            size_t pos = (size_t)target_len;
            if (remain_len) {
                combined[pos++] = '/';
                memcpy(combined + pos, cursor, remain_len);
                pos += remain_len;
            }
            if (trailing_slash && remain_len == 0)
                combined[pos++] = '/';
            combined[pos] = '\0';
            kfree(target);

            dentry_t *base;
            if (combined[0] == '/') {
                base = task_root();
            } else {
                base = current;
            }
            dentry_get(base);
            dentry_put(next);
            dentry_put(current);
            kfree(work);

            int sub_result;
            dentry_t *resolved = vfs_lookup_result_locked_ex(
                base, combined, follow_final, symlink_depth + 1, &sub_result);
            dentry_put(base);
            kfree(combined);
            *result = sub_result;
            return resolved;
        }

        if (more && (!next->inode || !S_ISDIR(next->inode->mode))) {
            dentry_put(next);
            *result = OS_ERR_NOT_DIR;
            goto fail;
        }
        dentry_put(current);
        current = next;
    }

    if (trailing_slash &&
        (!current->inode || !S_ISDIR(current->inode->mode))) {
        *result = OS_ERR_NOT_DIR;
        goto fail;
    }
    kfree(work);
    *result = VFS_LOOKUP_FOUND;
    return current;

fail:
    dentry_put(current);
    kfree(work);
    return NULL;
}


static dentry_t *vfs_lookup_result_locked(dentry_t *start,
                                          const char *target_path,
                                          int *result)
{
    return vfs_lookup_result_locked_ex(start, target_path, true, 0, result);
}

static dentry_t *vfs_lookup_result_locked_nofollow(dentry_t *start,
                                                   const char *target_path,
                                                   int *result)
{
    return vfs_lookup_result_locked_ex(start, target_path, false, 0, result);
}

dentry_t *__vfs_lookup_locked(dentry_t *start, const char *target_path)
{
    int result;
    return vfs_lookup_result_locked(start, target_path, &result);
}

/*
 * The returned dentry owns a reference, but not a super_block reference.
 * Callers that will keep using dentry->in_mnt must hold mount_lock for read
 * or call sb_get() before releasing namespace/mount protection.
 */
dentry_t *vfs_lookup_status(dentry_t *start, const char *target_path,
                            int *status){
    read_lock(&vfs_mgr.namespace_lock);
    dentry_t *ret = vfs_lookup_result_locked(start, target_path, status);
    read_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

dentry_t *vfs_lookup(dentry_t *start,const char *target_path){
    int status;
    return vfs_lookup_status(start, target_path, &status);
}

super_block_t *super_block_create(partition_t *device,int fstype){
    super_block_t *sb = (super_block_t *)kmalloc(sizeof(super_block_t));
    if (!sb)
        return NULL;
    memset(sb, 0, sizeof(*sb));
    if (device){
        sb->fs_type = (int32_t)(uint32_t)device->part_type;
        sb->part = device;
    }else{
        sb->fs_type = fstype;
    }
    atomic_set(&sb->fs_ref, 0);
    rwlock_init(&sb->sb_lock);
    sb->super_ops = NULL;
    return sb;
}

static uint8_t mount_fs(super_block_t *sb){
    if (!sb->fs_type)
        return -1;
    switch (sb->fs_type)
    {
    case FS_TYPE_RAMFS:
        sb->super_ops = &ramfs_super_ops;
        return 0;
    case FS_TYPE_DEVFS:
        sb->super_ops = &devfs_super_ops;
        return 0;
    case FS_TYPE_SYSFS:
        sb->super_ops = &sysfs_super_ops;
        return 0;
    case PARTITION_LINUX:
        sb->super_ops = &ext2_super_ops;
        return 0;
    case PARTITION_FAT32_CHS:
    case PARTITION_FAT32_LBA:
    case PARTITION_EFI_SYSTEM:
        sb->super_ops = &fat32_super_ops;
        return 0;
    default:
        return -1;
    }
}

dentry_t *dentry_create(const char *name,inode_t *inode){
    if (!name)
        return NULL;

    dentry_t *d = kmalloc(sizeof(dentry_t));
    if (!d)
        return NULL;

    size_t len = strlen(name) + 1;

    d->name = kmalloc(len);
    if (!d->name) {
        kfree(d);
        return NULL;
    }

    memcpy(d->name, (char*)name, len);

    d->parent = NULL;
    d->flags = 0;
    d->in_mnt = NULL;
    d->mounted_here = NULL;
    d->deleted = false;

    INIT_LIST_HEAD(&d->child_list);
    INIT_LIST_HEAD(&d->child_list_item);
    INIT_LIST_HEAD(&d->cache_list_item);

    atomic_set(&d->refcount, 1);
    atomic_set(&d->in_cache_list,0);

    // 🔑 dentry 持有 inode
    if (inode){
        d->inode = inode;
        inode_get(inode);
    }else{
        d->inode = NULL;
    }

    return d;
}

void dentry_get(dentry_t *dentry)
{
    // 零引用项仍可在父目录中被查到；计数和缓存成员资格必须一起改变。
    spin_lock(&vfs_mgr.dentry_cache_list.lock);
    if (atomic_read(&dentry->refcount) == 0 &&
        atomic_read(&dentry->in_cache_list)) {
        list_del_init(&dentry->cache_list_item);
        atomic_set(&dentry->in_cache_list, 0);
        atomic_dec(&vfs_mgr.dentry_cache_num);
    }
    atomic_inc(&dentry->refcount);
    spin_unlock(&vfs_mgr.dentry_cache_list.lock);
}

void dentry_put(dentry_t *dentry)
{
    if (!dentry) return;
    bool release = false;
    spin_lock(&vfs_mgr.dentry_cache_list.lock);
    if (atomic_dec_and_test(&dentry->refcount)) {
        if (dentry->deleted) {
            release = true;
        } else if (!atomic_read(&dentry->in_cache_list)) {
            list_add_tail(&dentry->cache_list_item,
                          &vfs_mgr.dentry_cache_list.list);
            atomic_set(&dentry->in_cache_list, 1);
            atomic_inc(&vfs_mgr.dentry_cache_num);
        }
    }
    spin_unlock(&vfs_mgr.dentry_cache_list.lock);
    if (release) {
        if (dentry->parent)
            dentry_put(dentry->parent);
        dentry_free(dentry);
    }
}

void dentry_delete(dentry_t *dentry){
    spin_lock(&vfs_mgr.dentry_cache_list.lock);
    dentry->deleted = true;
    if (atomic_read(&dentry->in_cache_list)){
        atomic_dec(&vfs_mgr.dentry_cache_num);
        list_del_init(&dentry->cache_list_item);
        atomic_set(&dentry->in_cache_list, 0);
    }
    spin_unlock(&vfs_mgr.dentry_cache_list.lock);
    dentry_put(dentry);
}

static void umount_cleanup_dentry(dentry_t *dentry)
{
    if (!dentry) return;
    list_head_t *pos,*next;
    list_for_each_safe(pos,next,&dentry->child_list){
        dentry_t *child = container_of(pos,dentry_t,child_list_item);
        // 子项可能是零引用缓存项；递归清理需要先取得一份引用。
        dentry_get(child);
        /* A deleted child may be freed by the recursive call. Unlink it
         * while the namespace is locked so the parent never retains a
         * pointer to freed memory during teardown. */
        list_del_init(&child->child_list_item);
        umount_cleanup_dentry(child);
    }
    // 根节点的现有引用由超级块转交；每个子项消费上面的临时引用。
    dentry_delete(dentry);
}

void inode_put(inode_t *inode){
    if (!inode)
        return;

    if (!atomic_dec_and_test(&inode->refcount))
        return;

    file_cache_inode_release(inode);
    if (atomic_read(&inode->refcount) != 0)
        return; /* A failed final writeback retains an orphan for retry. */
    if (inode->inode_ops && inode->inode_ops->delete)
        inode->inode_ops->delete(inode);
    fifo_inode_cleanup(inode);
    kfree(inode);
}

static int super_block_destroy(super_block_t *sb){
    if (!sb)
        return -1;
    if (atomic_read(&sb->fs_ref) != 0) {
        return -1;
    }
    if (sb->super_ops && sb->super_ops->put_super)
        sb->super_ops->put_super(sb);
    kfree(sb);
    return 0;
}

static int __vfs_mount_locked(partition_t *part, const char *target_path, int fstype)
{
    dentry_t *mountpoint = NULL;
    super_block_t *sb = NULL;
    inode_t *root_inode = NULL;
    dentry_t *root = NULL;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (part && !part->device.fs_dentry)
        return OS_ERR_UNAVAILABLE;

    mountpoint = vfs_lookup_result_locked(NULL, target_path, &lookup_result);
    if (!mountpoint) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out_unlock;
    }

    if ((mountpoint->flags & DENTRY_FLAG_MOUNTPOINT)||(mountpoint->flags & DENTRY_BLOCK_DEV)||(mountpoint->flags & DENTRY_CHARACTER_DEV)) {
        ret = OS_ERR_BUSY;
        goto out_put_mountpoint;
    }

    if (!S_ISDIR(mountpoint->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out_put_mountpoint;
    }

    if (mountpoint->in_mnt && mountpoint == mountpoint->in_mnt->root) {
        ret = OS_ERR_BUSY;
        goto out_put_mountpoint;
    }

    write_lock(&mountpoint->inode->i_meta_lock);
    bool empty = list_empty(&mountpoint->child_list);
    write_unlock(&mountpoint->inode->i_meta_lock);
    if (!empty) {
        // 目录非空
        ret = OS_ERR_NOT_EMPTY;
        goto out_put_mountpoint;
    }

    // 如果有设备，检查是否已挂载
    if (part && part->mounted_sb) {
        ret = OS_ERR_BUSY;
        goto out_put_mountpoint;
    }

    // 创建超级块，传入设备指针和文件系统类型
    if (part)
        sb = super_block_create(part, 0);       // 设备非空，fstype 参数被忽略
    else
        sb = super_block_create(NULL, fstype);  // 无设备，使用传入的 fstype

    if (!sb) {
        ret = OS_ERR_NO_MEMORY;
        goto out_put_mountpoint;
    }

    if (mount_fs(sb)) {
        ret = OS_ERR_UNSUPPORTED;
        goto out_destroy_sb;
    }

    if (!sb->super_ops || !sb->super_ops->read_root_inode) {
        ret = OS_ERR_UNSUPPORTED;
        goto out_destroy_sb;
    }

    root_inode = sb->super_ops->read_root_inode(sb, &ret);
    if (!root_inode) {
        goto out_destroy_sb;
    }

    root = dentry_create("/", root_inode);
    if (!root) {
        ret = OS_ERR_NO_MEMORY;
        goto out_put_inode;
    }
    root->in_mnt = sb;

    sb->root = root;
    sb->mountpoint = mountpoint;
    sb->part = part;   // 可能为 NULL

    mountpoint->flags |= DENTRY_FLAG_MOUNTPOINT;
    mountpoint->mounted_here = sb;

    if (part) {
        /* Every partition mount owns one device dentry reference until umount. */
        dentry_get(part->device.fs_dentry);
        write_lock(&part->parent->write_gate);
        part->mounted_sb = sb;
        write_unlock(&part->parent->write_gate);
    }

    list_add_tail(&sb->mount_list, &vfs_mgr.mount_list.list);

    if (mountpoint->inode && mountpoint->inode->sb) {
        atomic_inc(&mountpoint->inode->sb->fs_ref);
    }

    // 这里由于inode在create时ref为1,而且dentry_create时会增加ref,有ref问题,需要额外inode_put一次root
    inode_put(sb->root->inode);

    return 0;

out_put_inode:
    inode_put(root_inode);
out_destroy_sb:
    super_block_destroy(sb);
out_put_mountpoint:
    dentry_put(mountpoint);
out_unlock:
    if (part)
        klogf(KLOG_WARN, "mount", "%s on %s failed (%d)",
              part->device.name, target_path, ret);
    return ret;
}

int vfs_mount(partition_t *part, const char *target_path, int fstype){
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    int ret = __vfs_mount_locked(part,target_path,fstype);
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return ret;
}

/* Boot runs before user tasks receive a root/cwd reference.  All mountpoint
 * lookups and the root swap are serialized with normal namespace operations.
 * The lookup references to new mountpoints become the mounts' references. */
int vfs_promote_system_root(void)
{
    static const char *old_paths[] = { "/dev", "/sys" };
    static const char *new_paths[] = { "/persist/dev", "/persist/sys" };
    dentry_t *old_root = NULL, *system_root = NULL;
    dentry_t *old_points[2] = { NULL, NULL };
    dentry_t *new_points[2] = { NULL, NULL };
    super_block_t *mounted[2] = { NULL, NULL };
    int status = OS_ERR_BAD_FORMAT;

    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    old_root = vfs_mgr.root;
    system_root = vfs_lookup_result_locked(NULL, "/persist", &status);
    if (!system_root || !system_root->in_mnt ||
        system_root != system_root->in_mnt->root ||
        !system_root->in_mnt->part ||
        !system_root->in_mnt->mountpoint ||
        system_root->in_mnt->mountpoint->in_mnt != old_root->in_mnt) {
        status = OS_ERR_BAD_FORMAT;
        goto out;
    }
    for (unsigned i = 0; i < 2; i++) {
        old_points[i] = vfs_lookup_result_locked(NULL, old_paths[i], &status);
        if (!old_points[i] || !old_points[i]->in_mnt ||
            old_points[i] != old_points[i]->in_mnt->root ||
            !old_points[i]->in_mnt->mountpoint ||
            old_points[i]->in_mnt->mountpoint->in_mnt != old_root->in_mnt) {
            status = OS_ERR_BAD_FORMAT;
            goto out;
        }
        mounted[i] = old_points[i]->in_mnt;
        new_points[i] = vfs_lookup_result_locked(NULL, new_paths[i], &status);
        if (!new_points[i] || !new_points[i]->in_mnt ||
            new_points[i]->in_mnt != system_root->in_mnt ||
            !S_ISDIR(new_points[i]->inode->mode) ||
            (new_points[i]->flags & DENTRY_FLAG_MOUNTPOINT) ||
            !list_empty(&new_points[i]->child_list)) {
            status = OS_ERR_BAD_FORMAT;
            goto out;
        }
    }

    /* The SYSTEM root ceases to be a child mount of the temporary RAMFS. */
    super_block_t *system_sb = system_root->in_mnt;
    dentry_t *system_mp = system_sb->mountpoint;
    system_mp->flags &= ~DENTRY_FLAG_MOUNTPOINT;
    system_mp->mounted_here = NULL;
    system_sb->mountpoint = NULL;
    sb_put(system_mp->inode->sb);
    dentry_put(system_mp);

    for (unsigned i = 0; i < 2; i++) {
        dentry_t *old_mp = mounted[i]->mountpoint;
        old_mp->flags &= ~DENTRY_FLAG_MOUNTPOINT;
        old_mp->mounted_here = NULL;
        sb_put(old_mp->inode->sb);
        mounted[i]->mountpoint = new_points[i];
        new_points[i]->flags |= DENTRY_FLAG_MOUNTPOINT;
        new_points[i]->mounted_here = mounted[i];
        sb_get(system_sb);
        new_points[i] = NULL; /* mount now owns this lookup reference */
        dentry_put(old_mp);
    }

    getin_cwd(system_root);
    vfs_mgr.root = system_root;
    status = 0;
out:
    for (unsigned i = 0; i < 2; i++) {
        if (old_points[i]) dentry_put(old_points[i]);
        if (new_points[i]) dentry_put(new_points[i]);
    }
    if (system_root) dentry_put(system_root);
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    if (status == 0) exit_cwd(old_root);
    return status;
}

int sys_mount(const char *dev_path,const char *to_path){
    if (!dev_path || !to_path)
        return OS_ERR_INVALID;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    dentry_t *cwd = get_current()->cwd;
    dentry_t *dev = vfs_lookup_result_locked(cwd,dev_path,&lookup_result);
    if (!dev) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (!(dev->flags & DENTRY_BLOCK_DEV)) {
        ret = OS_ERR_INVALID;
        goto out_put_dev;
    }
    partition_t *part = dev->inode->private_data;
    if (part->device.type != BLOCK_PARTITION) {
        ret = OS_ERR_INVALID;
        goto out_put_dev;
    }
    if (part->mounted_sb != NULL) {
        ret = OS_ERR_BUSY;
        goto out_put_dev;
    }
    /* 这里给其它进程的fs都是disk fs */
    ret = __vfs_mount_locked(part,to_path,0);
out_put_dev:
    dentry_put(dev);
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return ret;
}

int sys_umount(const char *target_path)
{
    dentry_t *mountpoint = NULL;
    super_block_t *sb = NULL;
    super_block_t *parent_sb = NULL;
    partition_t *part = NULL;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!target_path || !target_path[0])
        return OS_ERR_INVALID;

    // 全程持有 namespace 写锁，保证卸载过程原子性
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);

    // 查找挂载点 dentry（从根开始）
    mountpoint = vfs_lookup_result_locked(task_root(), target_path,
                                          &lookup_result);
    if (!mountpoint) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out_unlock;
    }
    // 如果得到的 dentry 是被挂载文件系统的根，则通过它找到真正的挂载点
    if (mountpoint->in_mnt && mountpoint == mountpoint->in_mnt->root) {
        dentry_t *real_mountpoint = mountpoint->in_mnt->mountpoint;
        if (!real_mountpoint) {
            ret = OS_ERR_BUSY; /* The filesystem mounted as / has no parent. */
            goto out_put_mountpoint;
        }
        dentry_get(real_mountpoint);
        dentry_put(mountpoint);
        mountpoint = real_mountpoint;
    }

    // 检查是否为挂载点
    if (!(mountpoint->flags & DENTRY_FLAG_MOUNTPOINT)) {
        ret = OS_ERR_INVALID;
        goto out_put_mountpoint;
    }    
    sb = mountpoint->mounted_here;
    if (!sb) {
        // 标志位异常
        mountpoint->flags &= ~DENTRY_FLAG_MOUNTPOINT;
        ret = OS_ERR_BAD_FORMAT;
        goto out_put_mountpoint;
    }
    if (sb->fs_type == FS_TYPE_SYSFS) {
        ret = OS_ERR_BUSY;
        goto out_put_mountpoint;
    }

    // 检查文件系统是否可卸载（fs_ref == 0）
    if (atomic_read(&sb->fs_ref) != 0) {
        // 仍有活跃引用，返回 EBUSY
        ret = OS_ERR_BUSY;
        goto out_put_mountpoint;
    }
    /* Surprise removal has closed the block admission gate. Sync cannot
     * reach that device and its remaining dirty cache cannot be recovered, but
     * the mount still owns dentries, inodes and a partition reference. Let
     * umount release them once all users have closed their references. */
    bool offline = sb->part && sb->part->parent &&
        __atomic_load_n(&sb->part->parent->state, __ATOMIC_ACQUIRE) ==
            BLOCK_OFFLINE;
    if (!offline && file_cache_flush_super(sb) < 0) {
        ret = OS_ERR_IO;
        goto out_put_mountpoint;
    }
    if (!offline && sb->super_ops && sb->super_ops->sync_fs) {
        ret = sb->super_ops->sync_fs(sb);
        if (ret < 0)
            goto out_put_mountpoint;
    }
    /* Keep the mount intact if cached data or the device flush fails. Once
     * detached, callers could no longer retry sync through this filesystem. */
    if (sb->part && !offline) {
        ret = block_flush_disk(sb->part->parent);
        if (ret < 0)
            goto out_put_mountpoint;
    }
    // 父超级块
    if (sb->mountpoint) {
        parent_sb = sb->mountpoint->inode->sb;
    }

    part = sb->part;

    // 从全局挂载链表中移除
    list_del(&sb->mount_list);

    // 清除挂载点 dentry 的标志和指针
    mountpoint->flags &= ~DENTRY_FLAG_MOUNTPOINT;
    mountpoint->mounted_here = NULL;

    // 释放 super_block 持有的挂载点 dentry 引用（来自挂载时的保存）
    if (sb->mountpoint) {
        dentry_put(sb->mountpoint);
        sb->mountpoint = NULL;
    }

    // 释放 super_block 的根 dentry 引用
    if (sb->root) {
        umount_cleanup_dentry(sb->root);
        sb->root = NULL;
    }

    // 销毁 super_block（会调用 put_super 并释放内存）
    super_block_destroy(sb);

    // 释放查找时获得的挂载点 dentry 引用
    dentry_put(mountpoint);

    if (parent_sb)
        atomic_dec(&parent_sb->fs_ref);
    
    if (part){
        write_lock(&part->parent->write_gate);
        part->mounted_sb = NULL;
        write_unlock(&part->parent->write_gate);
        dentry_put(part->device.fs_dentry);
    }

    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return 0;

out_put_mountpoint:
    dentry_put(mountpoint);
out_unlock:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return ret;
}

// 分配一个空闲的文件描述符，返回 fd，若没有可用则返回 -1
int fd_alloc(pcb_t *proc)
{
    for (int i = 0; i < NR_OPEN_DEFAULT; i++) {
        if (proc->fds[i].file == NULL)
            return i;
    }
    return -1;  // 无可用
}

// 将 file 指针安装到指定的 fd
void fd_install(pcb_t *proc, int fd, struct file *file)
{
    if (fd < 0 || fd >= NR_OPEN_DEFAULT)
        return;
    proc->fds[fd].file = file;
    proc->fds[fd].flags = 0;
}

// 根据 fd 获取 file 指针，若 fd 无效或未打开则返回 NULL
struct file *fd_get(pcb_t *proc, int fd)
{
    if (fd < 0 || fd >= NR_OPEN_DEFAULT)
        return NULL;
    return proc->fds[fd].file;
}

/*
 * Resolve a *at(2) dirfd into a referenced starting dentry.  Absolute paths
 * ignore dirfd, as POSIX requires.  The caller owns the returned reference.
 */
static int vfs_start_from_fd(int dirfd, const char *path,
                             dentry_t **start_out, int *error)
{
    *start_out = NULL;
    *error = OS_ERR_UNCLASSIFIED;

    if (!path || !path[0]) {
        *error = OS_ERR_INVALID;
        return -1;
    }
    if (path[0] == '/')
        return 0;

    pcb_t *current = get_current();
    if (dirfd == AT_FDCWD) {
        dentry_t *cwd = current->cwd;
        if (!cwd) {
            *error = OS_ERR_NOT_FOUND;
            return -1;
        }
        dentry_get(cwd);
        *start_out = cwd;
        return 0;
    }
    if (dirfd < 0) {
        *error = OS_ERR_BAD_FD;
        return -1;
    }

    struct file *file = fd_get(current, dirfd);
    if (!file) {
        *error = OS_ERR_BAD_FD;
        return -1;
    }
    if (!file->dentry || !file->inode || !S_ISDIR(file->inode->mode)) {
        *error = OS_ERR_NOT_DIR;
        return -1;
    }
    dentry_get(file->dentry);
    *start_out = file->dentry;
    return 0;
}

// 关闭指定 fd（由系统调用 close 调用）
int fd_close(pcb_t *proc, int fd)
{
    struct file *file = fd_get(proc, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    /* POSIX record locks are released by any close of this file, even if
     * another descriptor still references the open file description. */
    posix_lock_close(proc, file);
    proc->fds[fd].file = NULL;
    proc->fds[fd].flags = 0;
    return vfs_close(file);  // 假设 vfs_close 释放 file 结构并返回 0 成功
}

void dentry_set_parent(dentry_t *parent,dentry_t *child){
    if (!parent||!child)
        return;
    dentry_get(parent);
    child->parent = parent;
    write_lock(&parent->inode->i_meta_lock);
    list_add_tail(&child->child_list_item,&parent->child_list);
    write_unlock(&parent->inode->i_meta_lock);
}

/// @brief 将路径分割为父目录路径和最后一个分量
/// @param path 路径字符串（可以绝对或相对）
/// @param dir_path 输出参数，指向父目录路径字符串（动态分配，调用者需 kfree）若父目录为空（即路径中只有一个分量），则返回空字符串
/// @name 输出参数，指向最后一个分量的起始位置（指向 path 内部，无需释放）
/// @return 成功，-1 失败（路径无效或最后一个分量为 "." 或 ".." 且用于创建时
/// @warning 本函数不会检查路径是否存在，只做字符串分割。
static int split_path(const char *path, char **dir_path, const char **name)
{
    int valid = vfs_validate_path(path);
    if (valid < 0) return valid;

    size_t end = strlen(path);
    while (end > 0 && path[end - 1] == '/')
        end--;

    if (end == 0) {
        /* Path consists only of slashes: the root directory. */
        *dir_path = kstrdup("/");
        if (!*dir_path)
            return OS_ERR_NO_MEMORY;
        *name = "";
        return 0;
    }

    size_t slash = end;
    while (slash > 0 && path[slash - 1] != '/')
        slash--;

    /* slash is the index just past the last separator, or zero if none. */
    *name = path + slash;

    if (slash == 0) {
        *dir_path = kstrdup("");
        if (!*dir_path)
            return OS_ERR_NO_MEMORY;
        return 0;
    }

    size_t parent_len = slash - 1;
    while (parent_len > 1 && path[parent_len - 1] == '/')
        parent_len--;

    if (parent_len == 0) {
        *dir_path = kstrdup("/");
        if (!*dir_path)
            return OS_ERR_NO_MEMORY;
    } else {
        char *parent = kmalloc(parent_len + 1);
        if (!parent)
            return OS_ERR_NO_MEMORY;
        memcpy(parent, path, parent_len);
        parent[parent_len] = '\0';
        *dir_path = parent;
    }
    return 0;
}

static int vfs_readlink_alloc(inode_t *inode, char **target_out)
{
    *target_out = NULL;
    if (!inode || !inode->inode_ops || !inode->inode_ops->readlink)
        return OS_ERR_UNSUPPORTED;
    char *target = kmalloc(USER_PATH_MAX_BYTES + 1);
    if (!target)
        return OS_ERR_NO_MEMORY;
    ssize_t length = inode->inode_ops->readlink(inode, target,
                                                USER_PATH_MAX_BYTES);
    if (length < 0) {
        kfree(target);
        return (int)length;
    }
    if ((size_t)length > USER_PATH_MAX_BYTES) {
        kfree(target);
        return OS_ERR_TOO_LARGE;
    }
    target[length] = '\0';
    if (length == 0) {
        kfree(target);
        return OS_ERR_NOT_FOUND;
    }
    int valid = vfs_validate_path(target);
    if (valid < 0) {
        kfree(target);
        return valid;
    }
    *target_out = target;
    return 0;
}

/*
 * Resolve the location where O_CREAT should create a name.  Unlike the normal
 * lookup result, this returns the effective parent and final name after
 * following a dangling final symlink.  The caller holds namespace_lock for
 * write, so the returned location cannot change before creation.
 */
static int vfs_lookup_create_target_locked(dentry_t *start, const char *path,
                                           bool follow_final,
                                           dentry_t **parent_out,
                                           char **name_out, bool *exists_out,
                                           unsigned int symlink_depth,
                                           int *result)
{
    *parent_out = NULL;
    *name_out = NULL;
    *exists_out = false;
    *result = OS_ERR_INVALID;

    *result = vfs_validate_path(path);
    if (*result < 0) {
        return -1;
    }
    if (symlink_depth > VFS_MAX_SYMLINKS) {
        *result = OS_ERR_SYMLINK_LOOP;
        return -1;
    }

    char *parent_path = NULL;
    const char *name = NULL;
    int ret = split_path(path, &parent_path, &name);
    if (ret < 0) {
        *result = ret;
        return -1;
    }
    bool trailing_slash = path[strlen(path) - 1] == '/';
    if (trailing_slash || !strcmp(name, ".") || !strcmp(name, "..")) {
        int type_result = OS_ERR_UNCLASSIFIED;
        dentry_t *typed = vfs_lookup_result_locked_ex(
            start, path, true, 0, &type_result);
        if (typed) {
            dentry_put(typed);
            *result = OS_ERR_IS_DIR;
        } else if (type_result == VFS_LOOKUP_MISSING) {
            *result = OS_ERR_NOT_FOUND;
        } else {
            *result = type_result < 0 ? type_result : OS_ERR_NOT_FOUND;
        }
        if (parent_path) kfree(parent_path);
        return -1;
    }
    if (!name || !name[0]) {
        if (parent_path) kfree(parent_path);
        *result = OS_ERR_INVALID;
        return -1;
    }

    dentry_t *parent;
    if (!parent_path[0]) {
        parent = start ? start : task_root();
        dentry_get(parent);
    } else {
        parent = vfs_lookup_result_locked(start, parent_path, result);
        if (!parent) {
            if (*result >= 0)
                *result = OS_ERR_NOT_FOUND;
            if (parent_path) kfree(parent_path);
            return -1;
        }
    }
    if (parent_path) kfree(parent_path);

    if (!parent->inode || !S_ISDIR(parent->inode->mode)) {
        dentry_put(parent);
        *result = OS_ERR_NOT_DIR;
        return -1;
    }

    dentry_t *existing = vfs_lookup_result_locked_nofollow(parent, name,
                                                            result);
    if (!existing) {
        if (*result != VFS_LOOKUP_MISSING) {
            dentry_put(parent);
            return -1;
        }
        char *copy = kstrdup(name);
        if (!copy) {
            dentry_put(parent);
            *result = OS_ERR_NO_MEMORY;
            return -1;
        }
        *parent_out = parent;
        *name_out = copy;
        *result = VFS_LOOKUP_FOUND;
        return 0;
    }

    if ((existing->inode->mode & S_IFMT) == S_IFLNK && follow_final) {
        char *target = NULL;
        ret = vfs_readlink_alloc(existing->inode, &target);
        if (ret < 0) {
            dentry_put(existing);
            dentry_put(parent);
            *result = ret;
            return -1;
        }

        dentry_t *base = target[0] == '/' ? task_root() : parent;
        dentry_get(base);
        dentry_put(existing);
        dentry_put(parent);

        int sub_result = OS_ERR_UNCLASSIFIED;
        int sub = vfs_lookup_create_target_locked(
            base, target, true, parent_out, name_out, exists_out,
            symlink_depth + 1, &sub_result);
        dentry_put(base);
        kfree(target);
        *result = sub_result;
        return sub;
    }

    dentry_put(existing);
    dentry_put(parent);
    *exists_out = true;
    *result = VFS_LOOKUP_FOUND;
    return 0;
}

/*
 * The caller must hold mount_lock for read until this function returns.
 * vfs_open_at() may take namespace_lock internally. The returned file owns
 * one reference to dentry->in_mnt, released by vfs_close().
 */
static struct file *vfs_open_at(dentry_t *start, const char *path, int flags,
                                int mode, int *error)
{
    dentry_t *dentry = NULL;
    dentry_t *parent = NULL;
    char *create_name = NULL;
    const char *filename = NULL;
    struct file *file;
    int ret;
    int lookup_result;

    *error = OS_ERR_INVALID;
    if (!path || path[0] == '\0')
        return NULL;

    // 确定起始 dentry
    pcb_t *current = get_current();
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = current->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    // 先尝试完整路径查找
    read_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked_ex(start, path,
                                         !(flags & O_NOFOLLOW), 0,
                                         &lookup_result);
    read_unlock(&vfs_mgr.namespace_lock);
    if (lookup_result < 0) {
        *error = lookup_result;
        dentry_put(start);
        return NULL;
    }
    if (dentry) {
        // 文件存在
        if (flags & O_CREAT && flags & O_EXCL) {
            *error = OS_ERR_EXISTS;
            dentry_put(dentry);
            dentry_put(start);
            return NULL;
        }
        // 存在则直接打开，释放 start 引用
        dentry_put(start);
        goto found;
    }

    // 文件不存在，如果需要创建
    if (!(flags & O_CREAT)) {
        *error = OS_ERR_NOT_FOUND;
        dentry_put(start);
        return NULL;
    }

    // 创建必须与其它创建、删除和查找串行；写锁内再次确认名称仍不存在。
    write_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked_ex(start, path,
                                         !(flags & O_NOFOLLOW), 0,
                                         &lookup_result);
    if (lookup_result < 0) {
        *error = lookup_result;
        goto create_fail_start;
    }
    if (dentry) {
        write_unlock(&vfs_mgr.namespace_lock);
        dentry_put(start);
        if (flags & O_EXCL) {
            *error = OS_ERR_EXISTS;
            dentry_put(dentry);
            return NULL;
        }
        goto found;
    }

    dentry_t *create_parent = NULL;
    bool exists = false;
    ret = vfs_lookup_create_target_locked(start, path,
                                          !(flags & O_EXCL),
                                          &create_parent, &create_name,
                                          &exists, 0, &lookup_result);
    if (ret < 0) {
        *error = lookup_result;
        goto create_fail_start;
    }
    if (exists) {
        *error = OS_ERR_EXISTS;
        goto create_fail_start;
    }
    parent = create_parent;
    filename = create_name;
    if (vfs_backing_disk_unavailable(parent->in_mnt)) {
        *error = OS_ERR_IO;
        goto create_fail_parent;
    }

    // 创建 dentry 对象（暂时没有 inode）
    dentry = dentry_create(filename, NULL);
    if (!dentry) {
        *error = OS_ERR_NO_MEMORY;
        goto create_fail_parent;
    }

    // 调用父目录的 create 方法
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->create) {
        *error = OS_ERR_READ_ONLY;
        goto create_fail_dentry;
    }
    dentry->in_mnt = parent->in_mnt;
    ret = parent->inode->inode_ops->create(parent->inode, dentry, mode);
    if (ret < 0) {
        *error = ret;
        goto create_fail_dentry;
    }
    // create 成功后，dentry->inode 已设置，且 dentry 已被加入父目录的 child_list
    // dentry 的 negative 标志已被清除
    // 释放临时 parent 引用（因为 dentry 已经持有 parent，并且我们不再需要单独的 parent）
    dentry_set_parent(parent, dentry);
    if (create_name) kfree(create_name);
    create_name = NULL;
    dentry_put(parent);
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);

    // 现在 dentry 有效，继续打开文件流程
    goto found;

create_fail_dentry:
    dentry_delete(dentry);
create_fail_parent:
    dentry_put(parent);
    if (create_name) kfree(create_name);
create_fail_start:
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return NULL;

found:
    if (vfs_backing_disk_unavailable(dentry->in_mnt)) {
        *error = OS_ERR_IO;
        dentry_put(dentry);
        return NULL;
    }
    /* O_DIRECTORY is a lookup constraint, not a hint.  Directories are
     * read-only streams here, so reject write modes before allocating a
     * file and before a backend open hook can run. */
    if ((flags & O_DIRECTORY) && !S_ISDIR(dentry->inode->mode)) {
        *error = OS_ERR_NOT_DIR;
        dentry_put(dentry);
        return NULL;
    }
    if (S_ISFIFO(dentry->inode->mode) && (flags & O_TRUNC)) {
        *error = OS_ERR_INVALID;
        dentry_put(dentry);
        return NULL;
    }
    if (S_ISDIR(dentry->inode->mode) &&
        ((flags & O_ACCMODE) != O_RDONLY || (flags & O_TRUNC))) {
        *error = OS_ERR_IS_DIR;
        dentry_put(dentry);
        return NULL;
    }
    /* Path lookup does not traverse symbolic links today. Reject a final
     * link explicitly when the caller requests O_NOFOLLOW. */
    if ((flags & O_NOFOLLOW) &&
        (dentry->inode->mode & S_IFMT) == S_IFLNK) {
        *error = OS_ERR_SYMLINK_LOOP;
        dentry_put(dentry);
        return NULL;
    }
    // 分配 file 结构
    file = (struct file *)kmalloc(sizeof(struct file));
    if (!file) {
        *error = OS_ERR_NO_MEMORY;
        dentry_put(dentry);
        return NULL;
    }
    memset(file, 0, sizeof(struct file));
    file->dentry = dentry;
    file->inode = dentry->inode;
    file->pos = 0;
    if (flags & O_APPEND) {
        read_lock(&dentry->inode->i_meta_lock);
        file->pos = dentry->inode->size;
        read_unlock(&dentry->inode->i_meta_lock);
    }
    file->flags = flags;
    mutex_init(&file->lock);
    atomic_set(&file->refcount, 1);
    file->file_ops = dentry->inode->default_file_ops;
    if (S_ISFIFO(dentry->inode->mode))
        file->file_ops = &fifo_file_ops;
    if (!file->file_ops) {
        *error = OS_ERR_UNSUPPORTED;
        kfree(file);
        dentry_put(dentry);
        return NULL;
    }

    if (S_ISFIFO(dentry->inode->mode)) {
        /* FIFO open can block; sys_open_start() calls this after it has
         * released mount_lock. */
        file->backend_open_pending = true;
        inode_get(dentry->inode);
        sb_get(file->dentry->in_mnt);
        return file;
    }

    if (file->file_ops->open) {
        ret = file->file_ops->open(dentry->inode, file);
        if (ret < 0) {
            *error = ret;
            kfree(file);
            dentry_put(dentry);
            return NULL;
        }
    }

    inode_get(dentry->inode);
    sb_get(file->dentry->in_mnt);

    return file;
}

static struct file *vfs_open(const char *path, int flags, int mode, int *error)
{
    return vfs_open_at(NULL, path, flags, mode, error);
}

static bool vfs_stream_io(const struct file *file)
{
    if (!file->inode) return true;
    /* devfs records the device kind on its dentry, not in inode->mode. */
    return (file->dentry &&
            (file->dentry->flags & DENTRY_CHARACTER_DEV)) ||
           (file->inode->mode & S_IFMT) == S_IFCHR ||
           (file->inode->mode & S_IFMT) == S_IFIFO;
}

ssize_t vfs_read(struct file *file, char *buf, size_t count)
{
    if (!file || !file->file_ops || !file->file_ops->read)
        return file && file->inode && S_ISDIR(file->inode->mode) ?
               OS_ERR_IS_DIR : OS_ERR_UNSUPPORTED;
    /* A terminal or pipe read can sleep waiting for input. Its peer may use
     * the same open file (dup/fork), so holding the offset lock would also
     * block that peer's write. These streams do not use file->pos. */
    int retries = 0;
retry:
    bool stream = vfs_stream_io(file);
    if (!file->inode)
        return file->file_ops->read(file, buf, count, NULL);
    if (!stream)
        mutex_lock(&file->lock);
    read_lock(&file->inode->i_meta_lock);
    if (vfs_backing_disk_unavailable(file->inode->sb)) {
        read_unlock(&file->inode->i_meta_lock);
        if (!stream) mutex_unlock(&file->lock);
        return OS_ERR_IO;
    }
    ssize_t ret;
    bool cache_handled = false;
    if (S_ISREG(file->inode->mode)) {
        ret = file_cache_read(file, buf, count, &cache_handled);
        if (cache_handled) {
            read_unlock(&file->inode->i_meta_lock);
            if (!stream) mutex_unlock(&file->lock);
            if (ret == OS_ERR_AGAIN && retries++ == 0) {
                if (file_cache_flush_all(false) < 0)
                    return OS_ERR_IO;
                goto retry;
            }
            return ret;
        }
    }
    ret = file->file_ops->read(file, buf, count, (int64_t*)&file->pos);
    read_unlock(&file->inode->i_meta_lock);
    if (!stream)
        mutex_unlock(&file->lock);
    return ret;
}

ssize_t vfs_write(struct file *file, const char *buf, size_t count)
{
    if (!file || !file->file_ops || !file->file_ops->write)
        return file && file->inode && S_ISDIR(file->inode->mode) ?
               OS_ERR_IS_DIR : OS_ERR_UNSUPPORTED;
    int retries = 0;
retry:
    bool stream = vfs_stream_io(file);
    if (!file->inode)
        return file->file_ops->write(file, buf, count, NULL);
    if (!stream)
        mutex_lock(&file->lock);
    mutex_lock(&file->inode->i_data_lock);
    /* Regular writes change size and data observed by readers. Device and
     * pipe I/O take the metadata lock for reading, allowing peers to read. */
    bool regular = S_ISREG(file->inode->mode);
    if (regular)
        write_lock(&file->inode->i_meta_lock);
    else
        read_lock(&file->inode->i_meta_lock);
    if (vfs_backing_disk_unavailable(file->inode->sb)) {
        if (regular)
            write_unlock(&file->inode->i_meta_lock);
        else
            read_unlock(&file->inode->i_meta_lock);
        mutex_unlock(&file->inode->i_data_lock);
        if (!stream) mutex_unlock(&file->lock);
        return OS_ERR_IO;
    }
    if (regular && (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_APPEND))
        file->pos = file->inode->size;
    ssize_t ret = file->file_ops->write(file, buf, count, (int64_t*)&file->pos);
    /* O_SYNC is a property of the open file description. Finish the data
     * write before entering the global sync path: sync_fs may need VFS and
     * filesystem locks held by this write. RAMFS and streams have no disk
     * durability barrier. */
    bool sync_write = ret > 0 &&
        (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_SYNC) &&
        ((regular && file->inode->sb && file->inode->sb->part) ||
         (file->dentry && (file->dentry->flags & DENTRY_BLOCK_DEV)));
    if (regular)
        write_unlock(&file->inode->i_meta_lock);
    else
        read_unlock(&file->inode->i_meta_lock);
    mutex_unlock(&file->inode->i_data_lock);
    if (!stream)
        mutex_unlock(&file->lock);
    if (regular && file->inode->sb &&
        file->inode->sb->fs_type == PARTITION_LINUX &&
        ret == OS_ERR_AGAIN && retries++ == 0) {
        if (file_cache_flush_all(false) < 0)
            return OS_ERR_IO;
        goto retry;
    }
    if (sync_write) {
        int sync_ret = vfs_fsync_file(file);
        if (sync_ret < 0)
            return sync_ret;
    }
    return ret;
}

int vfs_close(struct file *file)
{
    if (!file)
        return OS_ERR_BAD_FD;
    if (!atomic_dec_and_test(&file->refcount))
        return 0;  // 还有其他引用

    /* flock locks belong to the open file description, so they survive
     * dup() and are released only here. */
    flock_release_file(file);

    super_block_t *sb = NULL;
    if (file->dentry)
        sb = file->dentry->in_mnt;

    // 调用 release 方法
    if (file->file_ops && file->file_ops->release)
        file->file_ops->release(file->inode, file);

    // 释放 dentry,inode 引用
    if (file->inode)
        inode_put(file->inode);
    dentry_put(file->dentry);

    // 释放fs_ref
    sb_put(sb);

    // 释放 file 结构自身
    kfree(file);

    return 0;
}

static inline void dentry_free(dentry_t *dentry){
    if (dentry->inode) {
        inode_put(dentry->inode);
    }
    if (dentry->name)
        kfree(dentry->name);
    kfree(dentry);
}

static void dentry_cache_task(void)
{
    while (1) {
        dentry_t *dentry;
        spin_lock(&vfs_mgr.dentry_cache_list.lock);
        bool over_limit = atomic_read(&vfs_mgr.dentry_cache_num) >
                          DENTRY_CACHE_SIZE;
        spin_unlock(&vfs_mgr.dentry_cache_list.lock);
        if (!over_limit) {
            /* The cache is only a bound on retained dentries.  Do not
             * spin-yield when there is nothing to evict. */
            (void)sys_sleep_ms(1000);
            continue;
        }

        // 淘汰会修改父目录的子项链表；与 lookup、unlink 和 umount 串行。
        write_lock(&vfs_mgr.namespace_lock);
        // 从队列取出（已移出）
        spin_lock(&vfs_mgr.dentry_cache_list.lock);
        if (atomic_read(&vfs_mgr.dentry_cache_num) <= DENTRY_CACHE_SIZE) {
            spin_unlock(&vfs_mgr.dentry_cache_list.lock);
            write_unlock(&vfs_mgr.namespace_lock);
            (void)sys_sleep_ms(1000);
            continue;
        }
        dentry = list_first_entry(&vfs_mgr.dentry_cache_list.list, dentry_t, cache_list_item);
        list_del_init(&dentry->cache_list_item);
        spin_unlock(&vfs_mgr.dentry_cache_list.lock);

        // 获取父目录锁（若存在）
        inode_t *parent_inode = dentry->parent ? dentry->parent->inode : NULL;
        if (parent_inode)
            write_lock(&parent_inode->i_meta_lock);

        // 循环处理，应对并发释放
        while (1) {
            int ref = atomic_read(&dentry->refcount);
            if (ref == 0) {
                // 安全释放
                if (parent_inode) {
                    list_del_init(&dentry->child_list_item);
                    dentry_put(dentry->parent);  // 释放父目录引用
                }
                atomic_dec(&vfs_mgr.dentry_cache_num);
                if (parent_inode)
                    write_unlock(&parent_inode->i_meta_lock);
                dentry_free(dentry);
                write_unlock(&vfs_mgr.namespace_lock);
                break;  // 结束
            } else {
                // 需要放回队列
                spin_lock(&vfs_mgr.dentry_cache_list.lock);
                // 再次检查计数（可能在拿锁期间变化）
                if (atomic_read(&dentry->refcount) == 0) {
                    spin_unlock(&vfs_mgr.dentry_cache_list.lock);
                    continue;  // 重新检查，走释放路径
                }
                // 仍非0，放回队列（标志已为true，无需改）
                list_add_tail(&dentry->cache_list_item, &vfs_mgr.dentry_cache_list.list);
                spin_unlock(&vfs_mgr.dentry_cache_list.lock);
                if (parent_inode)
                    write_unlock(&parent_inode->i_meta_lock);
                write_unlock(&vfs_mgr.namespace_lock);
                break;  // 结束，等待下次处理
            }
        }
    }
}

int devfs_block_register(const char *name,int mode, struct file_operations *fops,block_device_t *bdev,uint64_t flags,bool locked)
{
    int ret = OS_ERR_UNAVAILABLE;
    if (!locked){
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
    }
    if (!devfs_sb)
        goto out;

    int lookup_result;
    dentry_t *find = vfs_lookup_result_locked(devfs_sb->root, name,
                                              &lookup_result);
    if (find){
        dentry_put(find);
        ret = OS_ERR_EXISTS;
        goto out;
    }
    if (lookup_result != VFS_LOOKUP_MISSING) {
        ret = lookup_result;
        goto out;
    }

    inode_t *new_node = kmalloc(sizeof(inode_t));
    if (!new_node){
        ret = OS_ERR_NO_MEMORY;
        goto out;
    }

    new_node->default_file_ops = fops;
    new_node->data_cache = NULL;
    new_node->fifo_data = NULL;
    new_node->deleting = false;
    mutex_init(&new_node->i_data_lock);
    rwlock_init(&new_node->i_meta_lock);
    new_node->ino = __sync_fetch_and_add(&devfs_next_ino, 1);
    new_node->inode_ops = &devfs_block_iops;
    INIT_LIST_HEAD(&new_node->lru_node);
    new_node->mode = mode;
    new_node->private_data = bdev;
    atomic_set(&new_node->refcount,1);
    atomic_set(&new_node->link_count,1);
    new_node->sb = devfs_sb;
    new_node->size = bdev->total_blocks * bdev->block_size;

    dentry_t *new_dentry = dentry_create(name,new_node);
    if (!new_dentry){
        kfree(new_node);
        ret = OS_ERR_NO_MEMORY;
        goto out;
    }
    block_get(bdev); /* inode owns this reference until its final delete */
    inode_put(new_node);  // dentry_create now owns the inode reference.
    new_dentry->in_mnt = devfs_sb;
    new_dentry->flags |= flags;
    dentry_set_parent(devfs_sb->root,new_dentry);
    /* A registered node keeps its devfs superblock mounted. */
    sb_get(devfs_sb);

    bdev->fs_dentry = new_dentry;
    
    ret = 0;
out:
    if (!locked){
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);
    }
    return ret;
}

int devfs_chr_register(const char *name, int mode, struct file_operations *fops, void *private_data, uint64_t flags, bool locked)
{
    int ret = -1;
    if (!locked){
        write_lock(&vfs_mgr.mount_lock);
        write_lock(&vfs_mgr.namespace_lock);
    }
    if (!devfs_sb)
        goto out;

    dentry_t *find = __vfs_lookup_locked(devfs_sb->root, name);
    if (find){
        dentry_put(find);
        goto out;
    }

    inode_t *new_node = kmalloc(sizeof(inode_t));
    if (!new_node){
        goto out;
    }

    new_node->default_file_ops = fops;
    new_node->data_cache = NULL;
    new_node->fifo_data = NULL;
    new_node->deleting = false;
    mutex_init(&new_node->i_data_lock);
    rwlock_init(&new_node->i_meta_lock);
    new_node->ino = __sync_fetch_and_add(&devfs_next_ino, 1);
    new_node->inode_ops = &devfs_root_iops;  // 使用现有的 devfs 根 inode 操作
    INIT_LIST_HEAD(&new_node->lru_node);
    new_node->mode = mode;
    new_node->private_data = private_data;   // 存储设备索引或设备号
    atomic_set(&new_node->refcount, 1);
    atomic_set(&new_node->link_count, 1);
    new_node->sb = devfs_sb;
    new_node->size = 0;

    dentry_t *new_dentry = dentry_create(name, new_node);
    if (!new_dentry){
        kfree(new_node);
        goto out;
    }
    inode_put(new_node);  // dentry_create now owns the inode reference.
    new_dentry->in_mnt = devfs_sb;
    new_dentry->flags |= flags;
    dentry_set_parent(devfs_sb->root, new_dentry);
    sb_get(devfs_sb);

    ret = 0;
out:
    if (!locked){
        write_unlock(&vfs_mgr.namespace_lock);
        write_unlock(&vfs_mgr.mount_lock);
    }
    return ret;
}

static dentry_t *devfs_find_child_locked(const char *name)
{
    if (!name || !devfs_sb || !devfs_sb->root)
        return NULL;
    dentry_t *parent = devfs_sb->root;
    list_head_t *pos;
    list_for_each(pos,&parent->child_list){
        dentry_t *child = container_of(pos,dentry_t,child_list_item);
        if (!strcmp(name,child->name))
            return child;
    }
    return NULL;
}

int __devfs_unregister_locked(const char *name)
{
    dentry_t *target = devfs_find_child_locked(name);
    if (!target)
        return -1;
    super_block_t *sb = target->in_mnt;
    list_del(&target->child_list_item);
    dentry_delete(target);
    sb_put(sb);
    return 0;
}

static int sys_open_start(dentry_t *start, const char *path,
                          int flags, int mode)
{
    /* vfs_open_at() relies on this read lock for dentry->in_mnt lifetime. */
    read_lock(&vfs_mgr.mount_lock);
    int error;
    struct file *file = vfs_open_at(start, path, flags, mode, &error);
    read_unlock(&vfs_mgr.mount_lock);
    if (!file)
        return error;

    if (file->backend_open_pending) {
        int open_error = file->file_ops->open(file->inode, file);
        if (open_error < 0) {
            vfs_close(file);
            return open_error;
        }
        file->backend_open_pending = false;
    }

    /* Truncate after dropping mount_lock. A mapped file may require a TLB
     * transaction and must not wait while holding the global VFS lock. */
    if ((flags & O_TRUNC) && file->dentry &&
        !(file->dentry->flags &
          (DENTRY_CHARACTER_DEV | DENTRY_BLOCK_DEV))) {
        inode_t *inode = file->inode;
        int result;
        if ((flags & O_ACCMODE) == O_RDONLY || !S_ISREG(inode->mode) ||
            !inode->inode_ops || !inode->inode_ops->setattr) {
            result = (flags & O_ACCMODE) == O_RDONLY ? OS_ERR_INVALID :
                     S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_READ_ONLY;
        } else {
            struct iattr attr = { .ia_valid = ATTR_SIZE, .ia_size = 0 };
            mutex_lock(&inode->i_data_lock);
            write_lock(&inode->i_meta_lock);
            result = file_cache_flush_inode_locked(inode);
            if (result == 0) result = vm_shared_set_size(inode, &attr);
            if (result == 0) file_cache_invalidate(inode);
            write_unlock(&inode->i_meta_lock);
            mutex_unlock(&inode->i_data_lock);
        }
        if (result < 0) {
            vfs_close(file);
            return result;
        }
        file->pos = 0;
    }

    pcb_t *current = get_current();
    int fd = fd_alloc(current);
    if (fd < 0) {
        vfs_close(file);
        return OS_ERR_TOO_MANY_FILES;
    }
    fd_install(current, fd, file);
    if (flags & O_CLOEXEC)
        current->fds[fd].flags = 1;
    return fd;
}

int sys_open(const char *path, int flags, int mode)
{
    return sys_open_start(NULL, path, flags, mode);
}

int sys_openat(int dirfd, const char *path, int flags, int mode)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = sys_open_start(start, path, flags, mode);
    if (start) dentry_put(start);
    return ret;
}

ssize_t kernel_read(int fd, char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    return vfs_read(file, buf, count);
}

ssize_t sys_read(int fd, char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file || (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE) == O_WRONLY)
        return OS_ERR_BAD_FD;
    /* Every file type, including block devices, measures count in bytes. */
    if (count > USER_IO_MAX_BYTES)
        return OS_ERR_TOO_LARGE;
    if (!user_buffer_accessible(current->cr3, buf, count, true))
        return OS_ERR_BAD_ADDRESS;
    if (!count)
        return 0;
    size_t window = count < 65536 ? count : 65536;
    char *staging = kmalloc(window);
    if (!staging)
        return OS_ERR_NO_MEMORY;
    size_t done = 0;
    int error = 0;
    while (done < count) {
        size_t wanted = count - done < window ? count - done : window;
        ssize_t got = vfs_read(file, staging, wanted);
        if (got <= 0) {
            error = (int)got;
            break;
        }
        error = copy_to_user(buf + done, staging, (size_t)got);
        if (error < 0)
            break;
        done += (size_t)got;
        if ((size_t)got < wanted || vfs_stream_io(file))
            break;
    }
    kfree(staging);
    return done ? (ssize_t)done : error;
}

ssize_t kernel_write(int fd, const char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    return vfs_write(file, buf, count);
}

ssize_t sys_write(int fd, const char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file || (__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE) == O_RDONLY)
        return OS_ERR_BAD_FD;
    if (count > USER_IO_MAX_BYTES)
        return OS_ERR_TOO_LARGE;
    if (!user_buffer_accessible(current->cr3, buf, count, false))
        return OS_ERR_BAD_ADDRESS;
    return vfs_write(file, buf, count);
}

int sys_close(int fd)
{
    pcb_t *current = get_current();
    return fd_close(current, fd);
}

int sys_tty_getattr(int fd, termios_t *settings)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    return pty_getattr(file, settings) == 0 ? 0 : OS_ERR_INVALID;
}

int sys_tty_setattr(int fd, const termios_t *settings)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    return pty_setattr(file, settings) == 0 ? 0 : OS_ERR_INVALID;
}

int sys_tty_getsize(int fd, tty_size_t *size)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    return pty_getsize(file, size) == 0 ? 0 : OS_ERR_INVALID;
}

int sys_tty_setsize(int fd, const tty_size_t *size)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    return pty_setsize(file, size) == 0 ? 0 : OS_ERR_INVALID;
}

int sys_pty_getindex(int fd)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    int index = pty_getindex(file);
    return index < 0 ? OS_ERR_INVALID : index;
}

int sys_tty_getpgrp(int fd)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    int pgid = pty_get_foreground(file);
    return pgid < 0 ? OS_ERR_INVALID : pgid;
}

int sys_tty_setpgrp(int fd, int pgid)
{
    struct file *file = fd_get(get_current(), fd);
    if (!file) return OS_ERR_BAD_FD;
    return pty_set_foreground(file, pgid) == 0 ? 0 : OS_ERR_INVALID;
}

off_t sys_lseek(int fd, off_t offset, int whence)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    off_t new_pos;
    uint64_t base;
    inode_t *inode;

    if (!file)
        return OS_ERR_BAD_FD;
    if (!file->inode)
        return OS_ERR_UNSUPPORTED;
    if (S_ISFIFO(file->inode->mode))
        return OS_ERR_SPIPE;

    mutex_lock(&file->lock);
    inode = file->inode;

    // 根据 whence 计算新位置
    switch (whence) {
    case SEEK_SET:
        base = 0;
        break;
    case SEEK_CUR:
        base = file->pos;
        break;
    case SEEK_END:
        read_lock(&inode->i_meta_lock);
        base = inode->size;
        read_unlock(&inode->i_meta_lock);
        break;
    default:
        goto failed;   
    }

    /* The base is unsigned, but the returned position is signed. Check the
     * full result before arithmetic can wrap or narrow it. */
    if (offset >= 0) {
        if (base > INT64_MAX - (uint64_t)offset)
            goto failed;
        new_pos = (off_t)(base + (uint64_t)offset);
    } else {
        uint64_t backwards = (uint64_t)(-(offset + 1)) + 1;
        if (base < backwards || base - backwards > INT64_MAX)
            goto failed;
        new_pos = (off_t)(base - backwards);
    }

    // 更新文件位置
    file->pos = new_pos;
    mutex_unlock(&file->lock);
    return new_pos;
failed:
    mutex_unlock(&file->lock);
    return OS_ERR_INVALID;
}

static int sys_mkdir_start(dentry_t *start, const char *path, int mode)
{
    dentry_t *parent = NULL;
    dentry_t *dentry = NULL;
    char *parent_path = NULL;
    const char *name;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    // 先尝试查找，若存在则返回错误
    dentry = vfs_lookup_result_locked_nofollow(start, path, &lookup_result);
    if (lookup_result < 0) {
        ret = lookup_result;
        goto out_put_start;
    }
    if (dentry) {
        dentry_put(dentry);
        ret = OS_ERR_EXISTS;
        goto out_put_start;
    }

    // 分割路径，获取父目录路径和最后一层名称
    ret = split_path(path, &parent_path, &name);
    if (ret < 0)
        goto out_put_start;
    ret = OS_ERR_INVALID;

    // 不允许以 "." 或 ".." 作为新目录名
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) {
        if (parent_path) kfree(parent_path);
        goto out_put_start;
    }

    // 查找父目录
    if (parent_path[0] == '\0') {
        parent = start;
        dentry_get(parent);   // 增加临时引用，统一释放
    } else {
        parent = vfs_lookup_result_locked(start, parent_path, &lookup_result);
        if (!parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            if (parent_path) kfree(parent_path);
            goto out_put_start;
        }
    }
    if (parent_path) kfree(parent_path);

    // 检查父目录是否为目录
    if (!S_ISDIR(parent->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        dentry_put(parent);
        goto out_put_start;
    }

    // 创建临时 dentry（尚未关联 inode）
    dentry = dentry_create(name, NULL);
    if (!dentry) {
        ret = OS_ERR_NO_MEMORY;
        dentry_put(parent);
        goto out_put_start;
    }

    // 调用具体文件系统的 mkdir 方法
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->mkdir) {
        ret = OS_ERR_READ_ONLY;
        dentry_delete(dentry);
        dentry_put(parent);
        goto out_put_start;
    }
    ret = parent->inode->inode_ops->mkdir(parent->inode, dentry, mode);
    if (ret < 0) {
        dentry_delete(dentry);
        dentry_put(parent);
        goto out_put_start;
    }
    dentry->in_mnt = parent->in_mnt;
    // mkdir 成功，将 dentry 加入父目录的 child_list，并建立引用关系
    dentry_set_parent(parent, dentry);

    // 释放临时创建的 dentry 引用（现在由父目录持有）
    dentry_put(dentry);
    // 释放父目录临时引用
    dentry_put(parent);
    // 释放起始点引用
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return 0;

out_put_start:
    if (start) dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_mkdir(const char *path, int mode)
{
    return sys_mkdir_start(NULL, path, mode);
}
static int sys_mknod_start(dentry_t *start, const char *path,
                           int mode, uint32_t rdev)
{
    dentry_t *parent = NULL;
    dentry_t *dentry = NULL;
    char *parent_path = NULL;
    const char *name;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if ((mode & S_IFMT) != S_IFIFO)
        return OS_ERR_UNSUPPORTED;
    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    dentry = vfs_lookup_result_locked_nofollow(start, path, &lookup_result);
    if (lookup_result < 0) {
        ret = lookup_result;
        goto out_start;
    }
    if (dentry) {
        dentry_put(dentry);
        ret = OS_ERR_EXISTS;
        goto out_start;
    }

    ret = split_path(path, &parent_path, &name);
    if (ret < 0)
        goto out_start;
    ret = OS_ERR_INVALID;
    if (!name || !name[0] || !strcmp(name, ".") || !strcmp(name, "..")) {
        kfree(parent_path);
        goto out_start;
    }

    if (!parent_path[0]) {
        parent = start;
        dentry_get(parent);
    } else {
        parent = vfs_lookup_result_locked(start, parent_path, &lookup_result);
        if (!parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            kfree(parent_path);
            goto out_start;
        }
    }
    kfree(parent_path);
    parent_path = NULL;

    if (!S_ISDIR(parent->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out_parent;
    }

    dentry = dentry_create(name, NULL);
    if (!dentry) {
        ret = OS_ERR_NO_MEMORY;
        goto out_parent;
    }
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->mknod) {
        ret = OS_ERR_READ_ONLY;
        goto out_dentry;
    }
    ret = parent->inode->inode_ops->mknod(parent->inode, dentry, mode, rdev);
    if (ret < 0)
        goto out_dentry;

    dentry->in_mnt = parent->in_mnt;
    dentry_set_parent(parent, dentry);
    dentry_put(dentry);
    dentry_put(parent);
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return 0;

out_dentry:
    dentry_delete(dentry);
out_parent:
    dentry_put(parent);
out_start:
    if (parent_path) kfree(parent_path);
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_mknodat(int dirfd, const char *path, int mode, uint32_t rdev)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = sys_mknod_start(start, path, mode, rdev);
    if (start) dentry_put(start);
    return ret;
}

int sys_mknod(const char *path, int mode, uint32_t rdev)
{
    return sys_mknodat(AT_FDCWD, path, mode, rdev);
}


int sys_mkdirat(int dirfd, const char *path, int mode)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = sys_mkdir_start(start, path, mode);
    if (start) dentry_put(start);
    return ret;
}

static int sys_rmdir_start(dentry_t *start, const char *path)
{
    dentry_t *parent = NULL;
    dentry_t *dentry = NULL;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    // 查找目标 dentry
    dentry = vfs_lookup_result_locked_nofollow(start, path, &lookup_result);
    if (!dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out_put_start;  // 不存在
    }

    // 检查是否为目录
    if (!S_ISDIR(dentry->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out_put_dentry;  // ENOTDIR
    }

    // 获取父目录
    parent = dentry->parent;
    if (!parent) {
        // 根目录不能删除
        ret = OS_ERR_BUSY;
        goto out_put_dentry;
    }
    dentry_get(parent);  // 临时引用

    // 检查目录是否为空（通过父目录的锁保护 child_list 的遍历）
    write_lock(&parent->inode->i_meta_lock);
    bool empty = list_empty(&dentry->child_list);
    write_unlock(&parent->inode->i_meta_lock);
    if (!empty) {
        ret = OS_ERR_NOT_EMPTY;
        goto out_put_parent;
    }

    // 检查目录不能是挂载点
    if (dentry->flags & DENTRY_FLAG_MOUNTPOINT) {
        ret = OS_ERR_BUSY;
        goto out_put_parent;
    }

    if (atomic_read(&dentry->refcount) != 1){
        ret = OS_ERR_BUSY;
        goto out_put_parent;
    }

    // 调用具体文件系统的 rmdir 方法
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->rmdir) {
        ret = OS_ERR_READ_ONLY;
        goto out_put_parent;
    }
    ret = parent->inode->inode_ops->rmdir(parent->inode, dentry);
    if (ret < 0)
        goto out_put_parent;

    // 从父目录的 child_list 中移除该 dentry
    write_lock(&parent->inode->i_meta_lock);
    list_del_init(&dentry->child_list_item);
    write_unlock(&parent->inode->i_meta_lock);

    // 释放 dentry 持有的父目录引用（来自 dentry_set_parent）
    dentry_put(parent);
    // 释放起始点引用
    dentry_put(start);

    if (dentry->inode)
        atomic_dec(&dentry->inode->link_count);
    dentry_delete(dentry);
    write_unlock(&vfs_mgr.namespace_lock);
    return 0;

out_put_parent:
    dentry_put(parent);
out_put_dentry:
    dentry_put(dentry);
out_put_start:
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_rmdir(const char *path)
{
    return sys_rmdir_start(NULL, path);
}

int sys_rmdirat(int dirfd, const char *path)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = sys_rmdir_start(start, path);
    if (start) dentry_put(start);
    return ret;
}

static int sys_unlink_start(dentry_t *start, const char *path)
{
    dentry_t *dentry = NULL;
    dentry_t *parent = NULL;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    // 全程持有 namespace 写锁，保证路径解析和删除的原子性
    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry（根或当前工作目录）
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    // 使用 __vfs_lookup_locked 在锁保护下查找目标 dentry
    dentry = vfs_lookup_result_locked_nofollow(start, path, &lookup_result);
    if (!dentry) {
        dentry_put(start);
        write_unlock(&vfs_mgr.namespace_lock);
        return lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
    }

    // 检查是否为目录（目录应由 rmdir 处理）
    if (S_ISDIR(dentry->inode->mode)) {
        dentry_put(dentry);
        dentry_put(start);
        write_unlock(&vfs_mgr.namespace_lock);
        return OS_ERR_IS_DIR;
    }

    // 获取父目录（dentry->parent 在锁保护下稳定）
    parent = dentry->parent;
    if (!parent) {
        // 理论上不会发生（根目录不会被删除）
        dentry_put(dentry);
        dentry_put(start);
        write_unlock(&vfs_mgr.namespace_lock);
        return OS_ERR_BUSY;
    }
    dentry_get(parent);  // 临时引用，后面要用

    // 调用具体文件系统的 unlink 方法
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->unlink) {
        ret = OS_ERR_READ_ONLY;
        goto out;
    }
    ret = parent->inode->inode_ops->unlink(parent->inode, dentry);
    if (ret < 0)
        goto out;

    // 从父目录的 child_list 中移除该 dentry（需要父目录 inode 的锁）
    write_lock(&parent->inode->i_meta_lock);
    list_del_init(&dentry->child_list_item);  // 从链表移除
    write_unlock(&parent->inode->i_meta_lock);

    dentry_put(parent);  // 对应 dentry_set_parent 时增加的引用
    dentry_put(start);

    if (dentry->inode)
        atomic_dec(&dentry->inode->link_count);
    dentry_delete(dentry);
    write_unlock(&vfs_mgr.namespace_lock);
    return 0;

out:
    // 错误处理：释放临时引用
    if (parent) dentry_put(parent);
    dentry_put(dentry);
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_unlink(const char *path)
{
    return sys_unlink_start(NULL, path);
}

int sys_unlinkat(int dirfd, const char *path, int flags)
{
    if (flags & ~AT_REMOVEDIR)
        return OS_ERR_INVALID;

    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret;
    if (flags & AT_REMOVEDIR)
        ret = sys_rmdir_start(start, path);
    else
        ret = sys_unlink_start(start, path);
    if (start) dentry_put(start);
    return ret;
}

static int sys_link_start(dentry_t *old_start, dentry_t *new_start,
                          const char *old_path, const char *new_path,
                          bool follow_old)
{
    dentry_t *old_dentry = NULL;
    dentry_t *parent = NULL;
    char *parent_path = NULL;
    const char *new_name = NULL;
    pcb_t *current = get_current();
    int lookup_result;
    int ret = OS_ERR_UNCLASSIFIED;

    if (!old_path || !old_path[0] || !new_path || !new_path[0])
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);
    if (old_path[0] == '/') {
        old_start = task_root();
        dentry_get(old_start);
    } else if (!old_start) {
        old_start = current->cwd;
        dentry_get(old_start);
    } else {
        dentry_get(old_start);
    }
    if (new_path[0] == '/') {
        new_start = task_root();
        dentry_get(new_start);
    } else if (!new_start) {
        new_start = current->cwd;
        dentry_get(new_start);
    } else {
        dentry_get(new_start);
    }

    old_dentry = follow_old
                     ? vfs_lookup_result_locked(old_start, old_path,
                                                &lookup_result)
                     : vfs_lookup_result_locked_nofollow(old_start, old_path,
                                                         &lookup_result);
    if (!old_dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (!old_dentry->inode) {
        ret = OS_ERR_BAD_FORMAT;
        goto out;
    }
    if (S_ISDIR(old_dentry->inode->mode)) {
        ret = OS_ERR_NOT_PERMITTED;
        goto out;
    }

    ret = split_path(new_path, &parent_path, &new_name);
    if (ret < 0)
        goto out;
    if (!new_name || !new_name[0] || !strcmp(new_name, ".") ||
        !strcmp(new_name, "..")) {
        ret = OS_ERR_INVALID;
        goto out;
    }

    if (!parent_path[0]) {
        parent = new_start;
        dentry_get(parent);
    } else {
        parent = vfs_lookup_result_locked(new_start, parent_path, &lookup_result);
        if (!parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            goto out;
        }
    }
    if (!parent->inode || !S_ISDIR(parent->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out;
    }
    if (old_dentry->inode->sb != parent->inode->sb) {
        ret = OS_ERR_CROSS_DEVICE;
        goto out;
    }

    dentry_t *exists = vfs_lookup_result_locked_nofollow(parent, new_name, &lookup_result);
    if (exists) {
        dentry_put(exists);
        ret = OS_ERR_EXISTS;
        goto out;
    }
    if (lookup_result != VFS_LOOKUP_MISSING) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (atomic_read(&old_dentry->inode->link_count) >= INT32_MAX) {
        ret = OS_ERR_TOO_MANY_LINKS;
        goto out;
    }
    if (!parent->inode->inode_ops || !parent->inode->inode_ops->link) {
        ret = OS_ERR_UNSUPPORTED;
        goto out;
    }

    dentry_t *new_dentry = dentry_create(new_name, old_dentry->inode);
    if (!new_dentry) {
        ret = OS_ERR_NO_MEMORY;
        goto out;
    }

    ret = parent->inode->inode_ops->link(parent->inode, old_dentry->inode,
                                         new_name);
    if (ret < 0) {
        dentry_delete(new_dentry);
        goto out;
    }

    /* The backend has created the directory entry and updated its own link
     * count.  Publish the new dentry and the VFS link count only now. */
    new_dentry->in_mnt = parent->in_mnt;
    dentry_set_parent(parent, new_dentry);
    atomic_inc(&old_dentry->inode->link_count);
    /* The namespace keeps a zero-reference dentry in its cache.  Retaining
     * the creation reference would also pin its parent after unlink. */
    dentry_put(new_dentry);
    ret = 0;

out:
    if (parent_path) kfree(parent_path);
    if (parent) dentry_put(parent);
    if (old_dentry) dentry_put(old_dentry);
    if (old_start) dentry_put(old_start);
    if (new_start) dentry_put(new_start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_link(const char *old_path, const char *new_path)
{
    return sys_link_start(NULL, NULL, old_path, new_path, false);
}

int sys_linkat(int olddirfd, const char *old_path,
               int newdirfd, const char *new_path, int flags)
{
    if (flags & ~AT_SYMLINK_FOLLOW)
        return OS_ERR_INVALID;

    dentry_t *old_start = NULL;
    dentry_t *new_start = NULL;
    int error;
    if (vfs_start_from_fd(olddirfd, old_path, &old_start, &error) < 0)
        return error;
    if (vfs_start_from_fd(newdirfd, new_path, &new_start, &error) < 0) {
        if (old_start) dentry_put(old_start);
        return error;
    }
    int ret = sys_link_start(old_start, new_start, old_path, new_path,
                             !!(flags & AT_SYMLINK_FOLLOW));
    if (old_start) dentry_put(old_start);
    if (new_start) dentry_put(new_start);
    return ret;
}

static int sys_symlink_start(dentry_t *start, const char *target,
                             const char *link_path)
{
    dentry_t *parent = NULL;
    char *parent_path = NULL;
    const char *name = NULL;
    pcb_t *current = get_current();
    int lookup_result;
    int ret = OS_ERR_UNCLASSIFIED;

    if (!target || !target[0] || !link_path || !link_path[0])
        return OS_ERR_INVALID;
    int valid = vfs_validate_path(target);
    if (valid < 0) return valid;

    write_lock(&vfs_mgr.namespace_lock);
    if (link_path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = current->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    ret = split_path(link_path, &parent_path, &name);
    if (ret < 0)
        goto out;
    if (!name || !name[0] || !strcmp(name, ".") || !strcmp(name, "..")) {
        ret = OS_ERR_INVALID;
        goto out;
    }
    if (!parent_path[0]) {
        parent = start;
        dentry_get(parent);
    } else {
        parent = vfs_lookup_result_locked(start, parent_path, &lookup_result);
        if (!parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            goto out;
        }
    }
    if (!parent->inode || !S_ISDIR(parent->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out;
    }

    dentry_t *exists = vfs_lookup_result_locked_nofollow(parent, name,
                                                          &lookup_result);
    if (exists) {
        dentry_put(exists);
        ret = OS_ERR_EXISTS;
        goto out;
    }
    if (lookup_result != VFS_LOOKUP_MISSING) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (!parent->inode->inode_ops ||
        !parent->inode->inode_ops->symlink) {
        ret = OS_ERR_UNSUPPORTED;
        goto out;
    }

    dentry_t *new_dentry = dentry_create(name, NULL);
    if (!new_dentry) {
        ret = OS_ERR_NO_MEMORY;
        goto out;
    }
    ret = parent->inode->inode_ops->symlink(parent->inode, new_dentry, target);
    if (ret < 0) {
        dentry_delete(new_dentry);
        goto out;
    }
    new_dentry->in_mnt = parent->in_mnt;
    dentry_set_parent(parent, new_dentry);
    /* Match mkdir/mknod: the new name is cached, not permanently referenced
     * by its creator.  Otherwise unlink leaves its parent busy forever. */
    dentry_put(new_dentry);
    ret = 0;

out:
    if (parent_path) kfree(parent_path);
    if (parent) dentry_put(parent);
    if (start) dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_symlink(const char *target, const char *link_path)
{
    return sys_symlink_start(NULL, target, link_path);
}

int sys_symlinkat(const char *target, int newdirfd, const char *link_path)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(newdirfd, link_path, &start, &error) < 0)
        return error;
    int ret = sys_symlink_start(start, target, link_path);
    if (start) dentry_put(start);
    return ret;
}

static int readlink_start(dentry_t *start, const char *path, char *buf,
                          size_t size, bool user_buffer)
{
    dentry_t *dentry = NULL;
    char *tmp = NULL;
    pcb_t *current = get_current();
    int lookup_result;
    int ret = OS_ERR_UNCLASSIFIED;

    if (!path || !path[0] || !buf || size > USER_PATH_MAX_BYTES)
        return OS_ERR_INVALID;
    if (size == 0)
        return 0;

    read_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = current->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }
    dentry = vfs_lookup_result_locked_nofollow(start, path, &lookup_result);
    if (!dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (!dentry->inode || (dentry->inode->mode & S_IFMT) != S_IFLNK) {
        ret = OS_ERR_INVALID;
        goto out;
    }
    if (!dentry->inode->inode_ops || !dentry->inode->inode_ops->readlink) {
        ret = OS_ERR_UNSUPPORTED;
        goto out;
    }
    ret = vfs_readlink_alloc(dentry->inode, &tmp);
    if (ret < 0)
        goto out;
    size_t length = strlen(tmp);
    if (length > size) length = size;
    ret = (int)length;
out:
    if (dentry) dentry_put(dentry);
    if (start) dentry_put(start);
    read_unlock(&vfs_mgr.namespace_lock);
    if (ret >= 0 && tmp) {
        if (user_buffer) {
            if (copy_to_user(buf, tmp, (size_t)ret) < 0)
                ret = OS_ERR_BAD_ADDRESS;
        } else {
            memcpy(buf, tmp, (size_t)ret);
        }
    }
    if (tmp) kfree(tmp);
    return ret;
}

int sys_readlink(const char *path, char *buf, size_t size)
{
    return readlink_start(NULL, path, buf, size, true);
}

int kernel_readlink(const char *path, char *buf, size_t size)
{
    return readlink_start(NULL, path, buf, size, false);
}

int sys_readlinkat(int dirfd, const char *path, char *buf, size_t size)
{
    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = readlink_start(start, path, buf, size, true);
    if (start) dentry_put(start);
    return ret;
}

static int sys_stat_start(dentry_t *start, const char *path, bool follow_final,
                          stat_t *stat)
{
    dentry_t *dentry = NULL;
    pcb_t *current = get_current();
    stat_t snapshot;
    int lookup_result;
    int ret = OS_ERR_UNCLASSIFIED;

    if (!path || !path[0] || !stat)
        return OS_ERR_INVALID;

    read_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = current->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }
    dentry = follow_final
                 ? vfs_lookup_result_locked(start, path, &lookup_result)
                 : vfs_lookup_result_locked_nofollow(start, path,
                                                     &lookup_result);
    if (!dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }
    if (!dentry->inode) {
        ret = OS_ERR_BAD_FORMAT;
        goto out;
    }

    inode_t *inode = dentry->inode;
    memset(&snapshot, 0, sizeof(snapshot));
    snapshot.dev = (uint64_t)(uintptr_t)inode->sb;
    snapshot.ino = inode->ino;
    snapshot.mode = inode->mode;
    snapshot.nlink = (uint32_t)atomic_read(&inode->link_count);
    snapshot.blksize = 4096;
    read_lock(&inode->i_meta_lock);
    snapshot.file_size = inode->size;
    if (inode->sb && inode->sb->fs_type == PARTITION_LINUX &&
        inode->private_data) {
        ext2_inode_t *ei = inode->private_data;
        ext2_fs_info_t *fsi = inode->sb->private_data;
        bool extended = fsi &&
            (fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE);
        snapshot.uid = (uint32_t)ei->i_uid |
                       ((uint32_t)ei->i_uid_high << 16);
        snapshot.gid = (uint32_t)ei->i_gid |
                       ((uint32_t)ei->i_gid_high << 16);
        snapshot.atime_sec = ext2_decode_timestamp(ei->i_atime,
                                                   extended ? ei->i_atime_extra : 0);
        snapshot.mtime_sec = ext2_decode_timestamp(ei->i_mtime,
                                                   extended ? ei->i_mtime_extra : 0);
        snapshot.ctime_sec = ext2_decode_timestamp(ei->i_ctime,
                                                   extended ? ei->i_ctime_extra : 0);
        snapshot.blocks = ei->i_blocks;
    } else if (inode->sb && inode->sb->fs_type == FS_TYPE_RAMFS &&
               inode->private_data) {
        ramfs_node_t *node = inode->private_data;
        snapshot.ino = node->ino;
        snapshot.blocks = (snapshot.file_size + 511) / 512;
        snapshot.atime_sec = node->atime_sec;
        snapshot.mtime_sec = node->mtime_sec;
        snapshot.ctime_sec = node->ctime_sec;
    } else if (inode->sb &&
               (inode->sb->fs_type == PARTITION_FAT32_CHS ||
                inode->sb->fs_type == PARTITION_FAT32_LBA ||
                inode->sb->fs_type == PARTITION_EFI_SYSTEM)) {
        fat32_fill_stat(inode, &snapshot);
    }
    read_unlock(&inode->i_meta_lock);

    ret = 0;

out:
    if (dentry) dentry_put(dentry);
    if (start) dentry_put(start);
    read_unlock(&vfs_mgr.namespace_lock);
    if (ret == 0 && copy_to_user(stat, &snapshot, sizeof(snapshot)) < 0)
        ret = OS_ERR_BAD_ADDRESS;
    return ret;
}

/*
 * There is no uid/gid permission model yet.  F_OK is exact; R/W/X are a
 * conservative mode-bit approximation so tools can detect obvious failures.
 */
int sys_faccessat(int dirfd, const char *path, int mode, int flags)
{
    if (mode & ~(R_OK | W_OK | X_OK))
        return OS_ERR_INVALID;
    if (flags & ~(AT_EACCESS | AT_SYMLINK_NOFOLLOW))
        return OS_ERR_INVALID;

    dentry_t *start = NULL;
    dentry_t *dentry = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    dentry_t *fd_start = start;

    int lookup_result;
    read_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }
    dentry = (flags & AT_SYMLINK_NOFOLLOW)
                 ? vfs_lookup_result_locked_nofollow(start, path,
                                                     &lookup_result)
                 : vfs_lookup_result_locked(start, path, &lookup_result);
    if (!dentry) {
        int ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        return ret;
    }

    if (!dentry->inode) {
        dentry_put(dentry);
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        return OS_ERR_BAD_FORMAT;
    }

    int ret = 0;
    /* This system has a single root credential.  Root bypasses R/W checks;
     * execute still requires at least one execute bit, as POSIX specifies. */
    if (mode & X_OK) {
        uint32_t m = dentry->inode->mode;
        if (!(m & (S_IXUSR | S_IXGRP | S_IXOTH)))
            ret = OS_ERR_ACCESS;
    }

    dentry_put(dentry);
    dentry_put(start);
    if (fd_start) dentry_put(fd_start);
    read_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_access(const char *path, int mode)
{
    return sys_faccessat(AT_FDCWD, path, mode, 0);
}

int sys_lstat(const char *path, stat_t *stat)
{
    return sys_stat_start(NULL, path, false, stat);
}

int sys_fstatat(int dirfd, const char *path, stat_t *stat, int flags)
{
    if (flags & ~(AT_SYMLINK_NOFOLLOW | AT_EMPTY_PATH))
        return OS_ERR_INVALID;
    if (!stat)
        return OS_ERR_INVALID;

    if ((flags & AT_EMPTY_PATH) && path && path[0] == '\0') {
        if (dirfd < 0)
            return OS_ERR_BAD_FD;
        return sys_fstat(dirfd, stat);
    }

    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    int ret = sys_stat_start(start, path,
                             !(flags & AT_SYMLINK_NOFOLLOW), stat);
    if (start) dentry_put(start);
    return ret;
}

int sys_chroot(const char *path)
{
    if (!path || !path[0])
        return OS_ERR_INVALID;
    pcb_t *current = get_current();
    dentry_t *dentry;
    int lookup_result;

    read_lock(&vfs_mgr.mount_lock);
    read_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked(current->cwd, path, &lookup_result);
    if (!dentry) {
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
    }
    if (!dentry->inode || !S_ISDIR(dentry->inode->mode)) {
        dentry_put(dentry);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_NOT_DIR;
    }
    if (!dentry->in_mnt) {
        dentry_put(dentry);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_BAD_FORMAT;
    }
    if (vfs_backing_disk_unavailable(dentry->in_mnt)) {
        dentry_put(dentry);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_IO;
    }

    dentry_get(dentry);
    sb_get(dentry->in_mnt);
    dentry_t *old_root = current->root;
    current->root = dentry;
    dentry_put(dentry);
    read_unlock(&vfs_mgr.namespace_lock);
    read_unlock(&vfs_mgr.mount_lock);
    if (old_root)
        exit_cwd(old_root);
    return 0;
}

int sys_chdir(const char *path)
{
    dentry_t *dentry;
    pcb_t *current = get_current();
    int lookup_result;

    read_lock(&vfs_mgr.mount_lock);
    read_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked(current->cwd, path, &lookup_result);
    read_unlock(&vfs_mgr.namespace_lock);
    if (!dentry) {
        read_unlock(&vfs_mgr.mount_lock);
        return lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
    }

    if (!S_ISDIR(dentry->inode->mode)) {
        dentry_put(dentry);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_NOT_DIR;
    }
    if (vfs_backing_disk_unavailable(dentry->in_mnt)) {
        dentry_put(dentry);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_IO;
    }

    sb_get(dentry->in_mnt);
    sb_put(current->cwd->in_mnt);

    dentry_put(current->cwd);
    current->cwd = dentry;
    read_unlock(&vfs_mgr.mount_lock);
    return 0;
}

int sys_ftruncate(int fd, off_t length)
{
    if (length < 0)
        return OS_ERR_INVALID;
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    if (!file->inode)
        return OS_ERR_UNSUPPORTED;

    // 检查写入权限（根据打开模式）
    if ((__atomic_load_n(&file->flags, __ATOMIC_ACQUIRE) & O_ACCMODE) == O_RDONLY)
        return OS_ERR_BAD_FD;

    inode_t *inode = file->inode;

    if (!S_ISREG(inode->mode)) {
        return S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;
    }

    if (!inode->inode_ops || !inode->inode_ops->setattr)
        return OS_ERR_READ_ONLY;

    // 准备属性
    struct iattr attr;
    attr.ia_valid = ATTR_SIZE;
    attr.ia_size = length;

    mutex_lock(&inode->i_data_lock);
    write_lock(&inode->i_meta_lock);

    // 调用具体文件系统的 setattr
    int ret = file_cache_flush_inode_locked(inode);
    if (ret == 0)
        ret = vm_shared_set_size(inode, &attr);
    if (ret == 0)
        file_cache_invalidate(inode);

    write_unlock(&inode->i_meta_lock);
    mutex_unlock(&inode->i_data_lock);
    return ret;
}

int sys_truncate(const char *path, off_t length)
{
    if (length < 0)
        return OS_ERR_INVALID;
    dentry_t *start = NULL;
    dentry_t *dentry = NULL;
    inode_t *inode;
    pcb_t *current = get_current();
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    // 路径查找引用不计入 fs_ref；在 setattr 完成前禁止卸载该文件系统。
    read_lock(&vfs_mgr.mount_lock);

    // 确定起始 dentry
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else {
        start = current->cwd;
        dentry_get(start);
    }

    read_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
    read_unlock(&vfs_mgr.namespace_lock);
    if (!dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }

    inode = dentry->inode;
    if (!inode) {
        ret = OS_ERR_UNAVAILABLE;
        goto out;
    }

    // 检查文件类型：普通文件才能截断
    if (!S_ISREG(inode->mode)) {
        ret = S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_INVALID;
        goto out;
    }

    // 检查写权限（简化：只要文件可写即可，具体权限检查可后续完善）
    // 这里省略权限检查，由文件系统 setattr 内部处理

    if (!inode->inode_ops || !inode->inode_ops->setattr) {
        ret = OS_ERR_READ_ONLY;
        goto out;
    }

    // 准备属性
    struct iattr attr;
    attr.ia_valid = ATTR_SIZE;
    attr.ia_size = length;

    /* Path lookup is complete. Pin the inode and mount, then release the
     * global mount lock before a dirty-page freeze can wait for CPU ACKs. */
    inode_get(inode);
    super_block_t *held_sb = dentry->in_mnt;
    sb_get(held_sb);
    dentry_put(dentry);
    dentry = NULL;
    dentry_put(start);
    start = NULL;
    read_unlock(&vfs_mgr.mount_lock);

    // 加 inode 元数据锁（写锁），保护 size 等元数据
    mutex_lock(&inode->i_data_lock);
    write_lock(&inode->i_meta_lock);
    ret = file_cache_flush_inode_locked(inode);
    if (ret == 0)
        ret = vm_shared_set_size(inode, &attr);
    if (ret == 0)
        file_cache_invalidate(inode);
    write_unlock(&inode->i_meta_lock);
    mutex_unlock(&inode->i_data_lock);
    inode_put(inode);
    sb_put(held_sb);
    return ret;
out:
    dentry_put(dentry);
    dentry_put(start);
    read_unlock(&vfs_mgr.mount_lock);
    return ret;
}

static int sys_rename_start(dentry_t *old_start, dentry_t *new_start,
                            const char *oldpath, const char *newpath)
{
    dentry_t *old_dentry = NULL;
    dentry_t *old_parent = NULL, *new_parent = NULL;
    dentry_t *target = NULL;
    char *old_parent_path = NULL, *new_parent_path = NULL;
    char *new_name_dup = NULL;
    const char *old_name, *new_name;
    pcb_t *current = get_current();
    int ret = OS_ERR_UNCLASSIFIED;
    int target_result;
    int lookup_result;

    if (!oldpath || !newpath || oldpath[0] == '\0' || newpath[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry
    if (oldpath[0] == '/') {
        old_start = task_root();
        dentry_get(old_start);
    } else if (!old_start) {
        old_start = current->cwd;
        dentry_get(old_start);
    } else {
        dentry_get(old_start);
    }

    if (newpath[0] == '/') {
        new_start = task_root();
        dentry_get(new_start);
    } else if (!new_start) {
        new_start = current->cwd;
        dentry_get(new_start);
    } else {
        dentry_get(new_start);
    }

    // 查找源 dentry
    old_dentry = vfs_lookup_result_locked_nofollow(old_start, oldpath, &lookup_result);
    if (!old_dentry) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out;
    }

    // 分割源路径
    ret = split_path(oldpath, &old_parent_path, &old_name);
    if (ret < 0)
        goto out;
    if (old_parent_path[0] == '\0') {
        old_parent = old_start;
        dentry_get(old_parent);
    } else {
        old_parent = vfs_lookup_result_locked(old_start, old_parent_path,
                                              &lookup_result);
        if (!old_parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            kfree(old_parent_path);
            goto out;
        }
    }
    kfree(old_parent_path);

    /* Lookup crosses mountpoints; the resolved source must still be a child
     * of the resolved old parent before either filesystem or VFS moves it. */
    if (old_dentry->parent != old_parent ||
        old_dentry->in_mnt != old_parent->in_mnt ||
        (old_dentry->flags & DENTRY_FLAG_MOUNTPOINT)) {
        ret = OS_ERR_BUSY;
        goto out;
    }

    // 分割目标路径
    ret = split_path(newpath, &new_parent_path, &new_name);
    if (ret < 0)
        goto out;
    if (!new_name[0] || !strcmp(new_name, ".") ||
        !strcmp(new_name, "..")) {
        ret = OS_ERR_INVALID;
        kfree(new_parent_path);
        goto out;
    }
    if (new_parent_path[0] == '\0') {
        new_parent = new_start;
        dentry_get(new_parent);
    } else {
        new_parent = vfs_lookup_result_locked(new_start, new_parent_path,
                                              &lookup_result);
        if (!new_parent) {
            ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
            kfree(new_parent_path);
            goto out;
        }
    }
    kfree(new_parent_path);

    if (!S_ISDIR(new_parent->inode->mode)) {
        ret = OS_ERR_NOT_DIR;
        goto out;
    }

    // 检查源和目标是否在同一文件系统
    if (old_parent->inode->sb != new_parent->inode->sb) {
        ret = OS_ERR_CROSS_DEVICE;
        goto out;
    }

    // 如果源是目录，检查目标是否在其子目录下（防止循环）
    if (S_ISDIR(old_dentry->inode->mode)) {
        dentry_t *tmp = new_parent;
        while (tmp) {
            if (tmp == old_dentry) {
                ret = OS_ERR_INVALID;
                goto out;
            }
            tmp = tmp->parent;
        }
    }

    // 完整查找会读底层文件系统；只查 child_list 会漏掉未缓存的目标项。
    target = vfs_lookup_result_locked_nofollow(new_start, newpath,
                                               &target_result);
    if (target) {
        bool same_file = target->inode && old_dentry->inode &&
                         target->inode->sb == old_dentry->inode->sb &&
                         target->inode->ino == old_dentry->inode->ino;
        if (same_file) {
            ret = 0;
            goto out;
        }
        if (target->parent != new_parent ||
            target->in_mnt != new_parent->in_mnt ||
            (target->flags & DENTRY_FLAG_MOUNTPOINT)) {
            ret = OS_ERR_BUSY;
            goto out;
        }
        bool source_dir = S_ISDIR(old_dentry->inode->mode);
        bool target_dir = S_ISDIR(target->inode->mode);
        if (source_dir != target_dir) {
            ret = source_dir ? OS_ERR_NOT_DIR : OS_ERR_IS_DIR;
            goto out;
        }
        if (target_dir) {
            if (!list_empty(&target->child_list)) {
                ret = OS_ERR_NOT_EMPTY;
                goto out;
            }
            if (atomic_read(&target->refcount) != 1) {
                ret = OS_ERR_BUSY;
                goto out;
            }
        }
        if (!new_parent->inode->inode_ops ||
            !(target_dir ? new_parent->inode->inode_ops->rmdir
                         : new_parent->inode->inode_ops->unlink)) {
            ret = OS_ERR_READ_ONLY;
            goto out;
        }
    }
    else if (target_result != VFS_LOOKUP_MISSING) {
        ret = target_result;
        goto out;
    }

    // 调用具体文件系统的 rename 方法（new_name 直接传递字符串）
    if (!old_parent->inode->inode_ops || !old_parent->inode->inode_ops->rename) {
        ret = OS_ERR_READ_ONLY;
        goto out;
    }
    // 先备好 VFS 名字，避免底层改名成功后才发现内存不足。
    new_name_dup = kstrdup(new_name);
    if (!new_name_dup) {
        ret = OS_ERR_NO_MEMORY;
        goto out;
    }

    if (target) {
        /* Namespace write lock covers both the existence check and removal.
         * Filesystems do not yet offer an atomic replace operation: a later
         * rename failure can leave the destination name absent. */
        bool target_dir = S_ISDIR(target->inode->mode);
        ret = target_dir
            ? new_parent->inode->inode_ops->rmdir(new_parent->inode, target)
            : new_parent->inode->inode_ops->unlink(new_parent->inode, target);
        if (ret < 0)
            goto out;
        write_lock(&new_parent->inode->i_meta_lock);
        list_del_init(&target->child_list_item);
        write_unlock(&new_parent->inode->i_meta_lock);
        atomic_dec(&target->inode->link_count);
        dentry_delete(target);
        target = NULL;
    }
    ret = old_parent->inode->inode_ops->rename(old_parent->inode, old_dentry,
                                               new_parent->inode, new_name_dup);
    if (ret < 0)
        goto out;

    // VFS 层更新：将 old_dentry 从旧父目录移到新父目录
    write_lock(&old_parent->inode->i_meta_lock);
    list_del_init(&old_dentry->child_list_item);
    write_unlock(&old_parent->inode->i_meta_lock);
    dentry_put(old_parent);   // 释放旧父目录引用

    write_lock(&new_parent->inode->i_meta_lock);
    list_add_tail(&old_dentry->child_list_item, &new_parent->child_list);
    write_unlock(&new_parent->inode->i_meta_lock);

    // 更新 old_dentry 的父指针和名称
    dentry_get(new_parent);   // 新父目录引用
    old_dentry->parent = new_parent;

    kfree(old_dentry->name);
    old_dentry->name = new_name_dup;
    new_name_dup = NULL;
    ret = 0;

out:
    if (target)
        dentry_put(target);
    if (new_name_dup)
        kfree(new_name_dup);
    if (old_dentry) dentry_put(old_dentry);
    if (old_parent) dentry_put(old_parent);
    if (new_parent) dentry_put(new_parent);
    dentry_put(old_start);
    dentry_put(new_start);
    write_unlock(&vfs_mgr.namespace_lock);
    return ret;
}

int sys_rename(const char *oldpath, const char *newpath)
{
    return sys_rename_start(NULL, NULL, oldpath, newpath);
}

int sys_renameat(int olddirfd, const char *oldpath,
                 int newdirfd, const char *newpath)
{
    dentry_t *old_start = NULL;
    dentry_t *new_start = NULL;
    int error;

    if (vfs_start_from_fd(olddirfd, oldpath, &old_start, &error) < 0)
        return error;
    if (vfs_start_from_fd(newdirfd, newpath, &new_start, &error) < 0) {
        if (old_start) dentry_put(old_start);
        return error;
    }

    int ret = sys_rename_start(old_start, new_start, oldpath, newpath);
    if (old_start) dentry_put(old_start);
    if (new_start) dentry_put(new_start);
    return ret;
}

int sys_flock(int fd, int operation)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    /* Keep the file alive while a blocking flock sleeps. */
    atomic_inc(&file->refcount);
    int result = flock_do(file, operation);
    (void)vfs_close(file);
    return result;
}

int sys_fcntl(int fd, int command, uintptr_t argument)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;

    switch (command) {
    case F_GETFD:
        return current->fds[fd].flags;
    case F_SETFD:
        current->fds[fd].flags = (uint8_t)(argument & FD_CLOEXEC);
        return 0;
    case F_GETFL:
        return __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE);
    case F_SETFL: {
        int old = __atomic_load_n(&file->flags, __ATOMIC_ACQUIRE);
        int next;
        do {
            next = (old & ~FCNTL_SETFL_MASK) |
                   ((int)argument & FCNTL_SETFL_MASK);
        } while (!__atomic_compare_exchange_n(&file->flags, &old, next,
                                               false, __ATOMIC_ACQ_REL,
                                               __ATOMIC_ACQUIRE));
        return 0;
    }
    case F_GETLK:
    case F_SETLK:
    case F_SETLKW: {
        if (!argument)
            return OS_ERR_BAD_ADDRESS;
        if (!user_buffer_accessible(current->cr3, (const void *)argument,
                                    sizeof(struct flock), true))
            return OS_ERR_BAD_ADDRESS;
        /* Pin the file across a potentially blocking F_SETLKW. */
        atomic_inc(&file->refcount);
        int lock_result = fcntl_lock_do(file, command, argument, current);
        (void)vfs_close(file);
        return lock_result;
    }
    case F_DUPFD:
    case F_DUPFD_CLOEXEC: {
        int minimum = (int)argument;
        if (minimum < 0)
            return OS_ERR_INVALID;
        int newfd = -1;
        for (int i = minimum; i < NR_OPEN_DEFAULT; i++) {
            if (!current->fds[i].file) {
                newfd = i;
                break;
            }
        }
        if (newfd < 0)
            return OS_ERR_TOO_MANY_FILES;
        atomic_inc(&file->refcount);
        current->fds[newfd].file = file;
        current->fds[newfd].flags =
            command == F_DUPFD_CLOEXEC ? FD_CLOEXEC : 0;
        return newfd;
    }
    default:
        return OS_ERR_INVALID;
    }
}

int sys_dup(int oldfd)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, oldfd);
    if (!file)
        return OS_ERR_BAD_FD;

    int newfd = fd_alloc(current);
    if (newfd < 0)
        return OS_ERR_TOO_MANY_FILES;

    atomic_inc(&file->refcount);
    current->fds[newfd].file = file;
    current->fds[newfd].flags = 0;
    return newfd;
}

int sys_dup2(int oldfd, int newfd)
{
    pcb_t *current = get_current();

    if (oldfd == newfd) {
        // 检查 oldfd 是否有效
        if (fd_get(current, oldfd))
            return newfd;
        else
            return OS_ERR_BAD_FD;
    }

    if (newfd < 0 || newfd >= NR_OPEN_DEFAULT)
        return OS_ERR_BAD_FD;

    struct file *oldfile = fd_get(current, oldfd);
    if (!oldfile)
        return OS_ERR_BAD_FD;

    struct file *target = current->fds[newfd].file;
    if (target == oldfile) {
        /* A distinct descriptor always loses FD_CLOEXEC after dup2,
         * even when both descriptors already share this file object. */
        current->fds[newfd].flags = 0;
        return newfd;
    }

    if (target) {
        fd_close(current, newfd);  // 关闭目标 fd，释放旧引用
    }

    atomic_inc(&oldfile->refcount);
    current->fds[newfd].file = oldfile;
    current->fds[newfd].flags = 0;
    return newfd;
}

int sys_getcwd(char *buf, size_t size)
{
    pcb_t *current = get_current();
    dentry_t *cur;
    dentry_t *names[256];  // 存储路径上的 dentry（从当前到根，但不包括根）
    char short_path[256];
    char *path = short_path;
    int depth = 0;
    int total_len = 0;
    int i;
    int ret = OS_ERR_BAD_FORMAT;

    // rename 会替换并释放 dentry 名称；遍历和生成快照期间保持命名空间稳定。
    read_lock(&vfs_mgr.namespace_lock);
    cur = current->cwd;

    if (!cur)
        goto out;

    // 回溯收集路径上的 dentry（不包括根）
    while (cur != task_root()) {
        if (!cur)
            goto out;
        if (depth >= 256) {
            ret = OS_ERR_TOO_LARGE;
            goto out;
        }
        if (cur->parent == NULL && cur->in_mnt != NULL) {
            // 当前是挂载根，需要切换到挂载点
            dentry_t *mntpt = cur->in_mnt->mountpoint;
            if (!mntpt) {
                // 异常，挂载点不存在
                goto out;
            }
            names[depth++] = mntpt;
            cur = mntpt->parent;
        } else {
            // 普通 dentry
            names[depth++] = cur;
            cur = cur->parent;
        }
    }

    // 计算总长度
    for (i = depth - 1; i >= 0; i--) {
        const char *name = names[i]->name;
        if (i == depth - 1 && name[0] == '/' && name[1] == '\0') {
            // 根目录的特殊情况，但这里不应该出现，因为根不会被收集
            total_len += 1;
        } else {
            if (i != depth - 1) total_len += 1; // 分隔符
            total_len += strlen(name);
        }
    }
    if (cur == task_root()) {
        // 根目录需要加 "/"
        total_len += 1;
    }

    if ((size_t)total_len + 1 > size) {
        ret = OS_ERR_TRUNCATED;
        goto out;
    }
    if (!user_buffer_accessible(current->cr3, buf, total_len + 1, true)) {
        ret = OS_ERR_BAD_ADDRESS;
        goto out;
    }

    if ((size_t)total_len + 1 > sizeof(short_path)) {
        path = kmalloc(total_len + 1);
        if (!path) {
            ret = OS_ERR_NO_MEMORY;
            goto out;
        }
    }

    // 在 namespace 锁内构建稳定快照；用户页可能缺失，放锁后再复制。
    int pos = 0;
    // 先处理根
    if (cur == task_root()) {
        path[pos++] = '/';
    }
    // 从根向下遍历 names（逆序）
    for (i = depth - 1; i >= 0; i--) {
        const char *name = names[i]->name;
        // 如果当前不是第一个组件，且上一个字符不是 '/', 则添加 '/'
        if (pos > 0 && path[pos-1] != '/') {
            path[pos++] = '/';
        }
        strcpy(path + pos, (char*)name);
        pos += strlen(name);
    }
    path[pos] = '\0';
    if (pos != total_len)
        goto out;

    ret = 0;
out:
    read_unlock(&vfs_mgr.namespace_lock);
    if (ret == 0)
        ret = copy_to_user(buf, path, total_len + 1);
    if (path && path != short_path)
        kfree(path);
    return ret;
}

int sys_reload_partition(char *target){
    if (!target)
        return OS_ERR_INVALID;
    int ret = OS_ERR_UNCLASSIFIED;
    pcb_t *current = get_current();
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    int lookup_result;
    dentry_t *d = vfs_lookup_result_locked(current->cwd, target, &lookup_result);
    if (!d) {
        ret = lookup_result == VFS_LOOKUP_MISSING ? OS_ERR_NOT_FOUND : lookup_result;
        goto out;
    }
    if (!d->inode || !(d->flags & DENTRY_BLOCK_DEV)) {
        ret = OS_ERR_INVALID;
        goto out_d_found;
    }
    real_device_t *real = d->inode->private_data;
    if (real->device.type != BLOCK_DISK) {
        ret = OS_ERR_INVALID;
        goto out_d_found;
    }
    if (real->device.fs_dentry != d || atomic_read(&d->refcount) != 2){
        ret = OS_ERR_BUSY;
        goto out_d_found;
    }
    
    bool able = true;
    list_head_t *pos;
    list_for_each(pos,&real->childs.list){
        partition_t *par = container_of(pos,partition_t,childs_list_item);
        if (!par->device.fs_dentry ||
            atomic_read(&par->device.fs_dentry->refcount) != 1 ||
            devfs_find_child_locked(par->device.name) != par->device.fs_dentry){
            able = false;
            break;
        }
    }
    if (!able) {
        ret = OS_ERR_BUSY;
        goto out_d_found;
    }
    
    list_head_t *next;
    list_for_each_safe(pos,next,&real->childs.list){
        partition_t *par = container_of(pos,partition_t,childs_list_item);
        if (__devfs_unregister_locked(par->device.name) != 0 ||
            block_unregister((block_device_t*)par) != 0)
            goto out_d_found;
    }
    ret = mbr_scan((block_device_t*)real,true);

out_d_found:
    dentry_put(d);
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    return ret;
}

int sys_getdents(int fd, void __user *dirp, size_t count)
{
    pcb_t *current = get_current();
    if (count < sizeof(struct dirent) + 1 || count > USER_IO_MAX_BYTES)
        return OS_ERR_INVALID;
    if (!user_buffer_accessible(current->cr3, dirp, count, true))
        return OS_ERR_BAD_ADDRESS;
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    if (!file->inode || !S_ISDIR(file->inode->mode))
        return OS_ERR_NOT_DIR;
    if (!file->file_ops || !file->file_ops->readdir)
        return OS_ERR_UNSUPPORTED;
    if (vfs_backing_disk_unavailable(file->inode->sb))
        return OS_ERR_IO;

    char *staging = kmalloc(count);
    if (!staging)
        return OS_ERR_NO_MEMORY;

    /* Backends still emit one record per call.  Stage a whole batch under
     * the VFS locks, then copy it out after unlocking so a lazy user page
     * cannot hold the namespace lock. */
    size_t filled = 0;
    int error = 0;
    read_lock(&vfs_mgr.namespace_lock);
    mutex_lock(&file->lock);
    read_lock(&file->inode->i_meta_lock);
    while (filled < count) {
        struct dirent *entry = (struct dirent *)(staging + filled);
        int ret = file->file_ops->readdir(file, entry, count - filled);
        if (ret == 0)
            break;
        if (ret < 0) {
            error = ret;
            break;
        }
        if ((size_t)ret > count - filled ||
            ret < (int)sizeof(struct dirent) + 1 ||
            entry->d_reclen != ret ||
            entry->d_reclen < sizeof(struct dirent) + 1) {
            error = OS_ERR_BAD_FORMAT;
            break;
        }
        size_t name_room = (size_t)ret - sizeof(struct dirent);
        size_t name_len = 0;
        while (name_len < name_room && entry->d_name[name_len]) name_len++;
        if (name_len > MAX_NAME) {
            error = OS_ERR_NAME_TOO_LONG;
            break;
        }
        if (!name_len || name_len == name_room ||
            !os_utf8_valid(entry->d_name, name_len)) {
            error = OS_ERR_INVALID_ENCODING;
            break;
        }
        filled += (size_t)ret;
    }
    read_unlock(&file->inode->i_meta_lock);
    mutex_unlock(&file->lock);
    read_unlock(&vfs_mgr.namespace_lock);

    int result;
    if (filled) {
        result = copy_to_user(dirp, staging, filled) == 0 ?
                 (int)filled : OS_ERR_BAD_ADDRESS;
    } else {
        result = error;
    }
    kfree(staging);
    /* An error after some records is reported as the successful prefix;
     * the next call can retry the backend. */
    return result;
}

int sys_sync(void)
{
    int result = file_cache_flush_all(false);
    super_block_t **mounts = NULL;
    size_t capacity = 0, count = 0;
    for (;;) {
        read_lock(&vfs_mgr.mount_lock);
        size_t needed = 0;
        list_head_t *pos;
        list_for_each(pos, &vfs_mgr.mount_list.list) needed++;
        read_unlock(&vfs_mgr.mount_lock);
        if (needed > capacity) {
            count = 0;
            if (mounts) {
                kfree(mounts);
                mounts = NULL;
            }
            if (needed > UINT32_MAX / sizeof(*mounts)) {
                result = OS_ERR_NO_MEMORY;
                mounts = NULL;
                break;
            }
            mounts = kmalloc(needed * sizeof(*mounts));
            if (!mounts) {
                result = OS_ERR_NO_MEMORY;
                break;
            }
            capacity = needed;
        }
        read_lock(&vfs_mgr.mount_lock);
        count = 0;
        list_for_each(pos, &vfs_mgr.mount_list.list) {
            if (count == capacity) break;
            super_block_t *sb = container_of(pos, super_block_t, mount_list);
            sb_get(sb);
            mounts[count++] = sb;
        }
        bool complete = pos == &vfs_mgr.mount_list.list;
        read_unlock(&vfs_mgr.mount_lock);
        if (complete) break;
        for (size_t i = 0; i < count; i++) sb_put(mounts[i]);
    }
    for (size_t i = 0; i < count; i++) {
        super_block_t *sb = mounts[i];
        if (sb->super_ops && sb->super_ops->sync_fs &&
            sb->super_ops->sync_fs(sb) < 0)
            result = OS_ERR_IO;
        sb_put(sb);
    }
    if (mounts) kfree(mounts);
    if (block_flush_all() < 0)
        result = OS_ERR_IO;
    return result;
}

static int vfs_fsync_file(file_t *file)
{
    if (!file || !file->file_ops) return OS_ERR_BAD_FD;
    if (file->inode && file->inode->sb &&
        file->inode->sb->fs_type == PARTITION_LINUX &&
        S_ISREG(file->inode->mode)) {
        inode_t *inode = file->inode;
        super_block_t *sb = inode->sb;
        inode_get(inode);
        sb_get(sb);
        int result = file_cache_flush_inode(inode);
        if (sb->super_ops && sb->super_ops->sync_fs &&
            sb->super_ops->sync_fs(sb) < 0)
            result = OS_ERR_IO;
        if (sb->part && block_flush_disk(sb->part->parent) < 0)
            result = OS_ERR_IO;
        sb_put(sb);
        inode_put(inode);
        return result;
    }
    return file->file_ops->fsync ? file->file_ops->fsync(file) :
           OS_ERR_INVALID;
}

int sys_fsync(int fd)
{
    file_t *file = fd_get(get_current(), fd);
    return file ? vfs_fsync_file(file) : OS_ERR_BAD_FD;
}

int kernel_fstat(int fd, stat_t *stat){
    pcb_t *current = get_current();
    file_t *file = fd_get(current, fd);
    uint64_t file_size = 0;
    uint64_t block_size = 1;
    uint64_t io_block_size = 4096;
    uint32_t mode = S_IFREG;
    bool special = false;
    if (!stat)
        return OS_ERR_BAD_ADDRESS;
    if (!file)
        return OS_ERR_BAD_FD;

    memset(stat, 0, sizeof(*stat));
    stat->block_size = 1;
    stat->nlink = 1;
    stat->blksize = io_block_size;
    if (file->file_ops && !file->dentry)
        mode = S_IFSOCK;

    if (file->dentry){
        if (file->dentry->flags & DENTRY_BLOCK_DEV){
            block_device_t *dev = file->inode ? file->inode->private_data : NULL;
            if (!dev || !dev->block_size)
                return OS_ERR_IO;
            block_size = dev->block_size;
            io_block_size = dev->block_size;
            stat->block_size = block_size;
            stat->blksize = io_block_size;
            mode = S_IFBLK | 0755;
            special = true;
        }else if (file->dentry->flags & DENTRY_CHARACTER_DEV){
            mode = S_IFCHR | 0755;
            special = true;
        }else if (file->dentry->flags & DENTRY_BLOCK_ROOT){
            mode = S_IFDIR | 0755;
            special = true;
        }
    }

    if (file->inode){
        inode_t *inode = file->inode;
        if (!special)
            mode = inode->mode;
        stat->dev = (uint64_t)(uintptr_t)inode->sb;
        stat->ino = inode->ino;
        stat->nlink = (uint32_t)atomic_read(&inode->link_count);
        read_lock(&inode->i_meta_lock);
        file_size = inode->size;
        if (inode->sb && inode->sb->fs_type == PARTITION_LINUX &&
            inode->private_data) {
            ext2_inode_t *ei = inode->private_data;
            ext2_fs_info_t *fsi = inode->sb->private_data;
            bool extended = fsi &&
                (fsi->es.s_feature_ro_compat & EXT2_FEATURE_RO_COMPAT_EXTRA_ISIZE);
            stat->uid = (uint32_t)ei->i_uid |
                        ((uint32_t)ei->i_uid_high << 16);
            stat->gid = (uint32_t)ei->i_gid |
                        ((uint32_t)ei->i_gid_high << 16);
            stat->atime_sec = ext2_decode_timestamp(ei->i_atime,
                                                    extended ? ei->i_atime_extra : 0);
            stat->mtime_sec = ext2_decode_timestamp(ei->i_mtime,
                                                    extended ? ei->i_mtime_extra : 0);
            stat->ctime_sec = ext2_decode_timestamp(ei->i_ctime,
                                                    extended ? ei->i_ctime_extra : 0);
            stat->blocks = ei->i_blocks;
            if (fsi && fsi->block_size)
                io_block_size = fsi->block_size;
        } else if (inode->sb && inode->sb->fs_type == FS_TYPE_RAMFS &&
                   inode->private_data) {
            ramfs_node_t *node = inode->private_data;
            stat->ino = node->ino;
            stat->blocks = (file_size + 511) / 512;
            stat->atime_sec = node->atime_sec;
            stat->mtime_sec = node->mtime_sec;
            stat->ctime_sec = node->ctime_sec;
        } else if (inode->sb &&
                   (inode->sb->fs_type == PARTITION_FAT32_CHS ||
                    inode->sb->fs_type == PARTITION_FAT32_LBA ||
                    inode->sb->fs_type == PARTITION_EFI_SYSTEM)) {
            fat32_fill_stat(inode, stat);
            io_block_size = stat->blksize;
        }
        read_unlock(&inode->i_meta_lock);
    }

    stat->mode = mode;
    stat->file_size = file_size;
    stat->blksize = io_block_size;
    return 0;
}

int sys_fstat(int fd, stat_t *stat){
    pcb_t *current = get_current();
    if (!user_buffer_accessible(current->cr3, stat, sizeof(*stat), true))
        return OS_ERR_BAD_ADDRESS;
    stat_t snapshot;
    int ret = kernel_fstat(fd, &snapshot);
    if (ret < 0) return ret;
    return copy_to_user(stat, &snapshot, sizeof(snapshot));
}

static int inode_set_times(inode_t *inode, const k_timespec_t *times)
{
    if (!inode || !inode->inode_ops || !inode->inode_ops->setattr)
        return OS_ERR_READ_ONLY;

    int64_t now = (int64_t)get_time();
    struct iattr attr;
    memset(&attr, 0, sizeof(attr));

    if (!times) {
        attr.ia_valid = ATTR_ATIME | ATTR_MTIME;
        attr.ia_atime_sec = now;
        attr.ia_mtime_sec = now;
    } else {
        for (int i = 0; i < 2; i++) {
            int64_t sec = times[i].sec;
            int64_t nsec = times[i].nsec;
            if (nsec == OS_UTIME_OMIT)
                continue;
            if (nsec == OS_UTIME_NOW) {
                sec = now;
                nsec = 0;
            } else if (nsec < 0 || nsec > 999999999) {
                return OS_ERR_INVALID;
            }
            if (i == 0) {
                attr.ia_valid |= ATTR_ATIME;
                attr.ia_atime_sec = sec;
                attr.ia_atime_nsec = (uint32_t)nsec;
            } else {
                attr.ia_valid |= ATTR_MTIME;
                attr.ia_mtime_sec = sec;
                attr.ia_mtime_nsec = (uint32_t)nsec;
            }
        }
    }

    if (!(attr.ia_valid & (ATTR_ATIME | ATTR_MTIME)))
        return 0;

    write_lock(&inode->i_meta_lock);
    int ret = inode->inode_ops->setattr(inode, &attr);
    write_unlock(&inode->i_meta_lock);
    return ret;
}

int sys_futimens(int fd, const k_timespec_t *times)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file || !file->inode)
        return OS_ERR_BAD_FD;
    return inode_set_times(file->inode, times);
}

int sys_utimensat(int dirfd, const char *path, const k_timespec_t *times,
                  int flags)
{
    if (flags & ~AT_SYMLINK_NOFOLLOW)
        return OS_ERR_INVALID;

    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    dentry_t *fd_start = start;

    read_lock(&vfs_mgr.mount_lock);
    read_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    int lookup_result;
    dentry_t *dentry = (flags & AT_SYMLINK_NOFOLLOW)
                           ? vfs_lookup_result_locked_nofollow(start, path,
                                                               &lookup_result)
                           : vfs_lookup_result_locked(start, path,
                                                      &lookup_result);
    if (!dentry) {
        int ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return ret;
    }
    if (!dentry->inode) {
        dentry_put(dentry);
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_BAD_FORMAT;
    }

    int ret = inode_set_times(dentry->inode, times);
    dentry_put(dentry);
    dentry_put(start);
    if (fd_start) dentry_put(fd_start);
    read_unlock(&vfs_mgr.namespace_lock);
    read_unlock(&vfs_mgr.mount_lock);
    return ret;
}

int sys_fchmod(int fd, int mode)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file || !file->inode)
        return OS_ERR_BAD_FD;
    inode_t *inode = file->inode;
    if (!inode->inode_ops || !inode->inode_ops->setattr)
        return OS_ERR_READ_ONLY;

    struct iattr attr = {
        .ia_valid = ATTR_MODE,
        .ia_mode = (uint32_t)mode,
    };
    write_lock(&inode->i_meta_lock);
    int ret = inode->inode_ops->setattr(inode, &attr);
    write_unlock(&inode->i_meta_lock);
    return ret;
}

int sys_fchmodat(int dirfd, const char *path, int mode, int flags)
{
    if (!path || !path[0])
        return OS_ERR_INVALID;
    if (flags & ~AT_SYMLINK_NOFOLLOW)
        return OS_ERR_INVALID;

    dentry_t *start = NULL;
    int error;
    if (vfs_start_from_fd(dirfd, path, &start, &error) < 0)
        return error;
    dentry_t *fd_start = start;

    read_lock(&vfs_mgr.mount_lock);
    read_lock(&vfs_mgr.namespace_lock);
    if (path[0] == '/') {
        start = task_root();
        dentry_get(start);
    } else if (!start) {
        start = get_current()->cwd;
        dentry_get(start);
    } else {
        dentry_get(start);
    }

    int lookup_result;
    dentry_t *dentry = (flags & AT_SYMLINK_NOFOLLOW)
                           ? vfs_lookup_result_locked_nofollow(start, path,
                                                               &lookup_result)
                           : vfs_lookup_result_locked(start, path,
                                                      &lookup_result);
    if (!dentry) {
        int ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return ret;
    }

    inode_t *inode = dentry->inode;
    if (!inode) {
        dentry_put(dentry);
        dentry_put(start);
        if (fd_start) dentry_put(fd_start);
        read_unlock(&vfs_mgr.namespace_lock);
        read_unlock(&vfs_mgr.mount_lock);
        return OS_ERR_BAD_FORMAT;
    }
    int ret;
    if (!inode->inode_ops || !inode->inode_ops->setattr) {
        ret = OS_ERR_READ_ONLY;
    } else {
        struct iattr attr = {
            .ia_valid = ATTR_MODE,
            .ia_mode = (uint32_t)mode,
        };
        write_lock(&inode->i_meta_lock);
        ret = inode->inode_ops->setattr(inode, &attr);
        write_unlock(&inode->i_meta_lock);
    }
    dentry_put(dentry);
    dentry_put(start);
    if (fd_start) dentry_put(fd_start);
    read_unlock(&vfs_mgr.namespace_lock);
    read_unlock(&vfs_mgr.mount_lock);
    return ret;
}

int sys_chmod(const char *path, int mode)
{
    return sys_fchmodat(AT_FDCWD, path, mode, 0);
}

int sys_uuid_config(char *path, char uuid[37], bool read){
    if (!path) return OS_ERR_INVALID;
    if (!uuid) return OS_ERR_BAD_ADDRESS;
    uint64_t cr3 = get_current()->cr3;
    char uuid_snapshot[37];
    if (read) {
        if (!user_buffer_accessible(cr3, uuid, sizeof(uuid_snapshot), true))
            return OS_ERR_BAD_ADDRESS;
    } else {
        /* Stop at an early NUL instead of probing past a short user string. */
        for (size_t i = 0; i < sizeof(uuid_snapshot); i++) {
            if (!user_buffer_accessible(cr3, uuid + i, 1, false))
                return OS_ERR_BAD_ADDRESS;
            uuid_snapshot[i] = uuid[i];
            if (uuid_snapshot[i] == '\0' && i != sizeof(uuid_snapshot) - 1)
                return OS_ERR_INVALID;
        }
        if (uuid_snapshot[sizeof(uuid_snapshot) - 1] != '\0')
            return OS_ERR_INVALID;
    }
    int ret = OS_ERR_NOT_FOUND;
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    dentry_t *cwd = get_current()->cwd;
    int lookup_result;
    dentry_t *dev = vfs_lookup_result_locked(cwd, path, &lookup_result);
    if (!dev) {
        ret = lookup_result == VFS_LOOKUP_MISSING ? OS_ERR_NOT_FOUND :
              lookup_result;
        goto out;
    }
    if (!(dev->flags & DENTRY_BLOCK_DEV)) {
        ret = OS_ERR_INVALID;
        goto out_put_dev;
    }
    partition_t *part = dev->inode->private_data;
    if (part->device.type != BLOCK_PARTITION) {
        ret = OS_ERR_INVALID;
        goto out_put_dev;
    }
    /* Reading the cached UUID is safe while mounted; changing the on-disk
     * superblock UUID would leave the mounted filesystem's identity stale. */
    if (!read && part->mounted_sb != NULL) {
        ret = OS_ERR_BUSY;
        goto out_put_dev;
    }
    if (read){
        ret = block_refresh_uuid(part);
        if (ret == 0 && part->uuid){
            memcpy(uuid_snapshot, part->uuid, sizeof(uuid_snapshot));
        } else if (ret == 0) ret = OS_ERR_BAD_FORMAT;
    } else{
        ret = write_uuid(part, uuid_snapshot);
    }
out_put_dev:
    dentry_put(dev);
out:
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    if (read && ret == 0)
        ret = copy_to_user(uuid, uuid_snapshot, sizeof(uuid_snapshot));
    return ret;
}
