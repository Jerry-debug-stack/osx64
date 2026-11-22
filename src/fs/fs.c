#include "mm/mm.h"
#include "fs/fs.h"
#include "uconst.h"
#include "fs/block.h"
#include "fs/fsmod.h"
#include "lib/string.h"
#include "view/view.h"
#include "const.h"
#include "task.h"
#include "fs/fcntl.h"

#include "fs/ramfs.h"
#include "fs/devfs.h"
#include "fs/sysfs.h"
#include "fs/ext2.h"
#include "fs/pty.h"

void init_block(void);

extern void init_cwd_for_started_tasks(struct dentry *root);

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

static struct file *vfs_open(const char *path, int flags, int mode, int *error);
ssize_t vfs_read(struct file *file, char *buf, size_t count);
ssize_t vfs_write(struct file *file, const char *buf, size_t count);
int vfs_close(struct file *file);

vfs_manager_t vfs_mgr;
char rootuuid[37] = "?";

void init_fs_mem(void){
    init_block();
    init_vfs_mgr();
    kernel_thread_link_init("fs_cache",dentry_cache_task,NULL);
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
    sys_mkdir("/sys",0755);
    if (__vfs_mount_locked(NULL, "/sys", FS_TYPE_SYSFS) ||
        sysfs_populate_boot_info()) {
        wb_printf("[  KERNEL PANIC  ] sysfs initialization failed!\n");
        halt();
    }
    sys_mkdir("/mnt",0755);
    sys_mkdir("/run",0755);
    sys_mkdir("/run/os",0755);
    sys_mkdir("/root",0755);

    init_cwd_for_started_tasks(vfs_mgr.root);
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

static dentry_t *vfs_lookup_result_locked(dentry_t *start,
                                          const char *target_path,
                                          int *result)
{
    *result = OS_ERR_INVALID;
    if (!target_path || target_path[0] == '\0')
        return NULL;

    dentry_t *current;
    char *path_copy;
    char *saveptr;
    char *token;

    // 确定起始点
    if (target_path[0] == '/') {
        current = vfs_mgr.root;
    } else {
        current = start ? start : vfs_mgr.root;
    }
    dentry_get(current);   // 增加查找者引用

    path_copy = kstrdup(target_path);
    if (!path_copy) {
        dentry_put(current);
        *result = OS_ERR_NO_MEMORY;
        return NULL;
    }

    token = strtok_r(path_copy, "/", &saveptr);
    while (token) {
        dentry_t *next = NULL;
        inode_t *current_inode = current->inode;

        // 处理 "." 和 ".."
        if (strcmp(token, ".") == 0) {
            next = current;
            dentry_get(next);
            goto handle_mount;
        }
        if (strcmp(token, "..") == 0) {
            // 判断当前是否在挂载点根
            if (current->in_mnt && current == current->in_mnt->root) {
                // 当前是挂载点根，应跳转到挂载点的父目录
                if (current->in_mnt->mountpoint) {
                    next = current->in_mnt->mountpoint->parent;
                    if (next)
                        dentry_get(next);
                    else
                        next = current; // 回退到自身（根目录的父目录是自身）
                } else {
                    next = current;
                    dentry_get(next);
                }
            } else {
                // 普通情况
                if (current->parent) {
                    next = current->parent;
                    dentry_get(next);
                } else {
                    next = current;
                    dentry_get(next);
                }
            }
            goto handle_mount;
        }

        if (!current_inode || !S_ISDIR(current_inode->mode)) {
            dentry_put(current);
            kfree(path_copy);
            *result = OS_ERR_NOT_DIR;
            return NULL;
        }

        // 读锁查找 child_list
        read_lock(&current_inode->i_meta_lock);
        struct list_head *pos;
        list_for_each(pos, &current->child_list) {
            dentry_t *child = container_of(pos, dentry_t, child_list_item);
            if (strcmp(child->name, token) == 0) {
                next = child;
                dentry_get(next);   // 查找者引用
                break;
            }
        }
        read_unlock(&current_inode->i_meta_lock);

        if (next)
            goto handle_mount;

        // 未找到，调用底层 lookup
        if (!current_inode->inode_ops || !current_inode->inode_ops->lookup) {
            dentry_put(current);
            kfree(path_copy);
            *result = VFS_LOOKUP_MISSING;
            return NULL;
        }

        dentry_t *tmp = dentry_create(token, NULL);  // refcount = 1 (缓存持有)
        if (!tmp) {
            dentry_put(current);
            kfree(path_copy);
            *result = OS_ERR_NO_MEMORY;
            return NULL;
        }

        int err = current_inode->inode_ops->lookup(current_inode, tmp);
        if (err != 0) {
            dentry_delete(tmp);   // 释放临时 dentry
            dentry_put(current);
            kfree(path_copy);
            *result = err;
            return NULL;
        }

        // lookup 成功，tmp->inode 已设置
        write_lock(&current_inode->i_meta_lock);
        // 再次检查是否已被其他线程插入
        list_for_each(pos, &current->child_list) {
            dentry_t *child = container_of(pos, dentry_t, child_list_item);
            if (strcmp(child->name, token) == 0) {
                next = child;
                dentry_get(next);
                dentry_delete(tmp);    // 释放临时 dentry
                break;
            }
        }
        if (!next) {
            // 插入新 dentry
            dentry_get(current);   // 子 dentry 持有父目录引用
            tmp->parent = current;
            list_add_tail(&tmp->child_list_item, &current->child_list);
            next = tmp;            // next 获得临时 dentry 的引用（创建者引用）
            // 注意：tmp 的 refcount 现在为 2（创建者 + 父目录持有）
        }
        write_unlock(&current_inode->i_meta_lock);

        // 如果 next 是已有 child，tmp 已被释放；如果 next 是 tmp，则 next 持有创建者引用
        // 继续处理挂载点

handle_mount:
        // 处理挂载点跳转：如果当前 dentry 是挂载点，则跳转到被挂载文件系统的根
        if (next && (next->flags & DENTRY_FLAG_MOUNTPOINT) && next->mounted_here) {
            dentry_t *mnt_root = next->mounted_here->root;
            if (mnt_root) {
                dentry_get(mnt_root);
                dentry_put(next);   // 释放原 next 的查找者引用
                next = mnt_root;
            }
        }

        // 释放上一级 current 的查找者引用，进入下一层
        dentry_put(current);
        current = next;
        token = strtok_r(NULL, "/", &saveptr);
    }

    kfree(path_copy);
    *result = VFS_LOOKUP_FOUND;
    return current;   // 返回的 current 包含查找者引用
}

dentry_t *__vfs_lookup_locked(dentry_t *start, const char *target_path)
{
    int result;
    return vfs_lookup_result_locked(start, target_path, &result);
}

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

    if (inode->inode_ops && inode->inode_ops->delete)
        inode->inode_ops->delete(inode);
    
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
        part->mounted_sb = sb;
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
    block_device_t *flush_disk = NULL;
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!target_path || !target_path[0])
        return OS_ERR_INVALID;

    // 全程持有 namespace 写锁，保证卸载过程原子性
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);

    // 查找挂载点 dentry（从根开始）
    mountpoint = vfs_lookup_result_locked(vfs_mgr.root, target_path,
                                          &lookup_result);
    if (!mountpoint) {
        ret = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto out_unlock;
    }
    // 如果得到的 dentry 是被挂载文件系统的根，则通过它找到真正的挂载点
    if (mountpoint->in_mnt && mountpoint == mountpoint->in_mnt->root) {
        dentry_t *real_mountpoint = mountpoint->in_mnt->mountpoint;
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
    if (sb->super_ops && sb->super_ops->sync_fs) {
        ret = sb->super_ops->sync_fs(sb);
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
        flush_disk = part->parent;
        block_get(flush_disk);
        part->mounted_sb = NULL;
        dentry_put(part->device.fs_dentry);
    }

    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    if (flush_disk) {
        ret = block_flush_disk(flush_disk);
        block_put(flush_disk);
        if (ret < 0) {
            if (ret == OS_ERR_UNCLASSIFIED)
                ret = OS_ERR_IO;
            wb_printf("[ VFS   ] filesystem unmounted, device cache flush failed (%d)\n", ret);
            /* Positive magnitude preserves the error while distinguishing
             * a completed unmount from a failure before detachment. */
            return -ret;
        }
        return ret;
    }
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
        if (proc->files[i] == NULL)
            return i;
    }
    return -1;  // 无可用
}

// 将 file 指针安装到指定的 fd
void fd_install(pcb_t *proc, int fd, struct file *file)
{
    if (fd < 0 || fd >= NR_OPEN_DEFAULT)
        return;
    proc->files[fd] = file;
}

// 根据 fd 获取 file 指针，若 fd 无效或未打开则返回 NULL
struct file *fd_get(pcb_t *proc, int fd)
{
    if (fd < 0 || fd >= NR_OPEN_DEFAULT)
        return NULL;
    return proc->files[fd];
}

// 关闭指定 fd（由系统调用 close 调用）
int fd_close(pcb_t *proc, int fd)
{
    struct file *file = fd_get(proc, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    proc->files[fd] = NULL;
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
    const char *p, *last_slash;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    // 找到路径最后一个非斜杠字符的位置
    p = path + strlen(path) - 1;
    while (p >= path && *p == '/')
        p--;

    if (p < path) {
        // 路径只包含斜杠，如 "/" 或 "///"
        *dir_path = kstrdup("/");
        if (!*dir_path) return OS_ERR_NO_MEMORY;
        *name = "";   // 空文件名，表示根目录自身
        return 0;
    }

    // 现在 p 指向最后一个非斜杠字符
    // 从 p 向前找到上一个 '/'（即路径分隔符）
    last_slash = p;
    while (last_slash >= path && *last_slash != '/')
        last_slash--;

    // 确定文件名部分
    *name = last_slash + 1;  // 即使 last_slash 指向 '/' 的前一个，+1 指向文件名首字符

    // 确定父目录部分
    if (last_slash < path) {
        // 没有斜杠，父目录为空
        *dir_path = kstrdup("");
        if (!*dir_path) return OS_ERR_NO_MEMORY;
    } else {
        // 有斜杠，截取 [path, last_slash) 作为父目录，并去除末尾多余的斜杠
        int parent_len = last_slash - path;
        // 去除父目录末尾多余的斜杠（保留一个？）
        while (parent_len > 1 && path[parent_len-1] == '/')
            parent_len--;
        if (parent_len == 0) {
            // 父目录是根目录 "/"
            *dir_path = kstrdup("/");
            if (!*dir_path) return OS_ERR_NO_MEMORY;
        } else {
            char *parent = kmalloc(parent_len + 1);
            if (!parent) return OS_ERR_NO_MEMORY;
            memcpy(parent, (void*)path, parent_len);
            parent[parent_len] = '\0';
            *dir_path = parent;
        }
    }

    // 如果用于创建文件，不允许最后一个分量为 "." 或 ".."
    // 调用者可以自行检查，这里不强制
    return 0;
}

static struct file *vfs_open(const char *path, int flags, int mode, int *error)
{
    dentry_t *dentry = NULL;
    dentry_t *parent = NULL;
    dentry_t *start = NULL;
    char *parent_path = NULL;
    const char *filename = NULL;
    struct file *file;
    int ret;
    int lookup_result;

    *error = OS_ERR_INVALID;
    if (!path || path[0] == '\0')
        return NULL;

    // 确定起始 dentry
    pcb_t *current = get_current();   // 假设存在获取当前进程的函数
    if (path[0] == '/') {
        start = vfs_mgr.root;
        dentry_get(start);
    } else {
        start = current->cwd;
        dentry_get(start);
    }

    // 先尝试完整路径查找
    read_lock(&vfs_mgr.namespace_lock);
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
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
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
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

    // 分割路径
    ret = split_path(path, &parent_path, &filename);
    if (ret < 0) {
        *error = ret;
        goto create_fail_start;
    }

    // 解析父目录
    if (parent_path[0] == '\0') {
        parent = start;
        dentry_get(parent);
    } else {
        parent = vfs_lookup_result_locked(start, parent_path, &lookup_result);
    }
    kfree(parent_path);
    if (!parent) {
        *error = lookup_result < 0 ? lookup_result : OS_ERR_NOT_FOUND;
        goto create_fail_start;
    }

    // 检查父目录是否为目录
    if (!S_ISDIR(parent->inode->mode)) {
        *error = OS_ERR_NOT_DIR;
        goto create_fail_parent;
    }

    // 检查文件名是否有效（不能为 "." 或 ".."）
    if (strcmp(filename, ".") == 0 || strcmp(filename, "..") == 0)
        goto create_fail_parent;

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
    dentry_put(parent);
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);

    // 现在 dentry 有效，继续打开文件流程
    goto found;

create_fail_dentry:
    dentry_delete(dentry);
create_fail_parent:
    dentry_put(parent);
create_fail_start:
    dentry_put(start);
    write_unlock(&vfs_mgr.namespace_lock);
    return NULL;

found:
    /* Path lookup does not traverse symbolic links today. Reject a final
     * link explicitly when the caller requests O_NOFOLLOW. */
    if ((flags & O_NOFOLLOW) &&
        (dentry->inode->mode & S_IFMT) == S_IFLNK) {
        *error = OS_ERR_UNSUPPORTED;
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
    if (!file->file_ops) {
        *error = OS_ERR_UNSUPPORTED;
        kfree(file);
        dentry_put(dentry);
        return NULL;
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

    if (flags & O_TRUNC) {
        inode_t *inode = file->inode;
        if ((flags & O_ACCMODE) == O_RDONLY || !S_ISREG(inode->mode) ||
            !inode->inode_ops || !inode->inode_ops->setattr) {
            *error = (flags & O_ACCMODE) == O_RDONLY ? OS_ERR_INVALID :
                     S_ISDIR(inode->mode) ? OS_ERR_IS_DIR : OS_ERR_READ_ONLY;
            goto open_fail;
        }
        struct iattr attr = { .ia_valid = ATTR_SIZE, .ia_size = 0 };
        mutex_lock(&inode->i_data_lock);
        write_lock(&inode->i_meta_lock);
        ret = inode->inode_ops->setattr(inode, &attr);
        write_unlock(&inode->i_meta_lock);
        mutex_unlock(&inode->i_data_lock);
        if (ret < 0) {
            *error = ret;
            goto open_fail;
        }
        file->pos = 0;
    }

    inode_get(dentry->inode);
    sb_get(file->dentry->in_mnt);

    return file;

open_fail:
    if (file->file_ops->release)
        file->file_ops->release(file->inode, file);
    kfree(file);
    dentry_put(dentry);
    return NULL;
}

static bool vfs_stream_io(const struct file *file)
{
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
    bool stream = vfs_stream_io(file);
    if (!stream)
        mutex_lock(&file->lock);
    read_lock(&file->inode->i_meta_lock);
    ssize_t ret = file->file_ops->read(file, buf, count, (int64_t*)&file->pos);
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
    bool stream = vfs_stream_io(file);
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
    if (regular && (file->flags & O_APPEND))
        file->pos = file->inode->size;
    ssize_t ret = file->file_ops->write(file, buf, count, (int64_t*)&file->pos);
    if (regular)
        write_unlock(&file->inode->i_meta_lock);
    else
        read_unlock(&file->inode->i_meta_lock);
    mutex_unlock(&file->inode->i_data_lock);
    if (!stream)
        mutex_unlock(&file->lock);
    return ret;
}

int vfs_close(struct file *file)
{
    if (!file)
        return OS_ERR_BAD_FD;
    if (!atomic_dec_and_test(&file->refcount))
        return 0;  // 还有其他引用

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
            sys_yield();
            continue;
        }

        // 淘汰会修改父目录的子项链表；与 lookup、unlink 和 umount 串行。
        write_lock(&vfs_mgr.namespace_lock);
        // 从队列取出（已移出）
        spin_lock(&vfs_mgr.dentry_cache_list.lock);
        if (atomic_read(&vfs_mgr.dentry_cache_num) <= DENTRY_CACHE_SIZE) {
            spin_unlock(&vfs_mgr.dentry_cache_list.lock);
            write_unlock(&vfs_mgr.namespace_lock);
            sys_yield();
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
    new_node->deleting = false;
    mutex_init(&new_node->i_data_lock);
    rwlock_init(&new_node->i_meta_lock);
    new_node->ino = 0;
    new_node->inode_ops = &devfs_block_iops;
    INIT_LIST_HEAD(&new_node->lru_node);
    new_node->mode = mode;
    new_node->private_data = bdev;
    atomic_set(&new_node->refcount,1);
    atomic_set(&new_node->link_count,1);
    new_node->sb = devfs_sb;
    new_node->size = bdev->total_blocks;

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
    new_node->deleting = false;
    mutex_init(&new_node->i_data_lock);
    rwlock_init(&new_node->i_meta_lock);
    new_node->ino = 0;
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

int sys_open(const char *path, int flags, int mode)
{
    read_lock(&vfs_mgr.mount_lock);
    int error;
    struct file *file = vfs_open(path, flags, mode, &error);
    read_unlock(&vfs_mgr.mount_lock);
    if (!file)
        return error;

    pcb_t *current = get_current();
    int fd = fd_alloc(current);
    if (fd < 0) {
        vfs_close(file);
        return OS_ERR_TOO_MANY_FILES;
    }
    fd_install(current, fd, file);
    return fd;
}

ssize_t kernel_read(int fd, char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    if (!file)
        return OS_ERR_BAD_FD;
    return vfs_read(file, buf, count);
}

static int user_io_buffer_bytes(struct file *file, size_t count, size_t *bytes)
{
    size_t unit = 1;
    if (file->dentry && (file->dentry->flags & DENTRY_BLOCK_DEV)) {
        /* Block-device count is in sectors; the user buffer is in bytes. */
        block_device_t *dev = file->inode ? file->inode->private_data : NULL;
        if (!dev || !dev->block_size)
            return OS_ERR_IO;
        unit = dev->block_size;
    }
    if (unit > USER_IO_MAX_BYTES || count > USER_IO_MAX_BYTES / unit)
        return OS_ERR_TOO_LARGE;
    *bytes = count * unit;
    return 0;
}

ssize_t sys_read(int fd, char *buf, size_t count)
{
    pcb_t *current = get_current();
    struct file *file = fd_get(current, fd);
    size_t bytes;
    if (!file || (file->flags & O_ACCMODE) == O_WRONLY)
        return OS_ERR_BAD_FD;
    int ret = user_io_buffer_bytes(file, count, &bytes);
    if (ret < 0) return ret;
    if (!user_buffer_accessible(current->cr3, buf, bytes, true))
        return OS_ERR_BAD_ADDRESS;
    return vfs_read(file, buf, count);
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
    size_t bytes;
    if (!file || (file->flags & O_ACCMODE) == O_RDONLY)
        return OS_ERR_BAD_FD;
    int ret = user_io_buffer_bytes(file, count, &bytes);
    if (ret < 0) return ret;
    if (!user_buffer_accessible(current->cr3, buf, bytes, false))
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

int sys_mkdir(const char *path, int mode)
{
    dentry_t *start = NULL;
    dentry_t *parent = NULL;
    dentry_t *dentry = NULL;
    char *parent_path = NULL;
    const char *name;
    pcb_t *current = get_current();
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry
    if (path[0] == '/') {
        start = vfs_mgr.root;
        dentry_get(start);
    } else {
        start = current->cwd;
        dentry_get(start);
    }

    // 先尝试查找，若存在则返回错误
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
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
        kfree(parent_path);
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
            kfree(parent_path);
            goto out_put_start;
        }
    }
    kfree(parent_path);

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

int sys_rmdir(const char *path)
{
    dentry_t *start = NULL;
    dentry_t *parent = NULL;
    dentry_t *dentry = NULL;
    pcb_t *current = get_current();
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry
    if (path[0] == '/') {
        start = vfs_mgr.root;
        dentry_get(start);
    } else {
        start = current->cwd;
        dentry_get(start);
    }

    // 查找目标 dentry
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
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

int sys_unlink(const char *path)
{
    dentry_t *dentry = NULL;
    dentry_t *parent = NULL;
    dentry_t *start = NULL;
    pcb_t *current = get_current();
    int ret = OS_ERR_UNCLASSIFIED;
    int lookup_result;

    if (!path || path[0] == '\0')
        return OS_ERR_INVALID;

    // 全程持有 namespace 写锁，保证路径解析和删除的原子性
    write_lock(&vfs_mgr.namespace_lock);

    // 确定起始 dentry（根或当前工作目录）
    if (path[0] == '/')
        start = vfs_mgr.root;
    else
        start = current->cwd;
    dentry_get(start);  // 临时引用，防止被释放

    // 使用 __vfs_lookup_locked 在锁保护下查找目标 dentry
    dentry = vfs_lookup_result_locked(start, path, &lookup_result);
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
    if ((file->flags & O_ACCMODE) == O_RDONLY)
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
    int ret = inode->inode_ops->setattr(inode, &attr);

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
        start = vfs_mgr.root;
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

    // 加 inode 元数据锁（写锁），保护 size 等元数据
    mutex_lock(&inode->i_data_lock);
    write_lock(&inode->i_meta_lock);
    ret = inode->inode_ops->setattr(inode, &attr);
    write_unlock(&inode->i_meta_lock);
    mutex_unlock(&inode->i_data_lock);

out:
    dentry_put(dentry);
    dentry_put(start);
    read_unlock(&vfs_mgr.mount_lock);
    return ret;
}

int sys_rename(const char *oldpath, const char *newpath)
{
    dentry_t *old_start = NULL, *new_start = NULL;
    dentry_t *old_dentry = NULL;
    dentry_t *old_parent = NULL, *new_parent = NULL;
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
    if (oldpath[0] == '/')
        old_start = vfs_mgr.root;
    else
        old_start = current->cwd;
    dentry_get(old_start);

    if (newpath[0] == '/')
        new_start = vfs_mgr.root;
    else
        new_start = current->cwd;
    dentry_get(new_start);

    // 查找源 dentry
    old_dentry = vfs_lookup_result_locked(old_start, oldpath, &lookup_result);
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
    dentry_t *target = vfs_lookup_result_locked(new_start, newpath,
                                                &target_result);
    if (target) {
        bool same_file = target->inode && old_dentry->inode &&
                         target->inode->sb == old_dentry->inode->sb &&
                         target->inode->ino == old_dentry->inode->ino;
        dentry_put(target);
        if (same_file)
            ret = 0;
        else
            ret = OS_ERR_EXISTS;
        goto out;
    }
    if (target_result != VFS_LOOKUP_MISSING) {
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
    current->files[newfd] = file;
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

    struct file *target = current->files[newfd];
    if (target == oldfile) {
        // 已经指向同一个文件，无需操作
        return newfd;
    }

    if (target) {
        fd_close(current, newfd);  // 关闭目标 fd，释放旧引用
    }

    atomic_inc(&oldfile->refcount);
    current->files[newfd] = oldfile;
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
    while (cur != vfs_mgr.root) {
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
    if (cur == vfs_mgr.root) {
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
    if (cur == vfs_mgr.root) {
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

int sys_getdent(int fd, struct dirent __user *dirp, unsigned int count)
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

    /* Backends emit one bounded record. Stage it while the namespace and
     * inode are locked, then touch the potentially lazy user page afterward. */
    _Alignas(struct dirent) char record[VFS_DIRENT_MAX_BYTES] = {0};
    unsigned int capacity = count < sizeof(record) ? count : sizeof(record);
    read_lock(&vfs_mgr.namespace_lock);
    mutex_lock(&file->lock);
    read_lock(&file->inode->i_meta_lock);
    int ret = file->file_ops->readdir(file, (struct dirent *)record, capacity);
    read_unlock(&file->inode->i_meta_lock);
    mutex_unlock(&file->lock);
    read_unlock(&vfs_mgr.namespace_lock);
    if (ret <= 0)
        return ret;
    struct dirent *entry = (struct dirent *)record;
    if (entry->d_reclen < sizeof(*entry) + 1 ||
        entry->d_reclen != ret || entry->d_reclen > capacity)
        return OS_ERR_BAD_FORMAT;
    return copy_to_user(dirp, entry, ret) == 0 ? ret : OS_ERR_BAD_ADDRESS;
}

int sys_sync(void){
    write_lock(&vfs_mgr.mount_lock);
    write_lock(&vfs_mgr.namespace_lock);
    int ret = 0;
    list_head_t *pos;
    list_for_each(pos,&vfs_mgr.mount_list.list){
        super_block_t *sb = container_of(pos,super_block_t,mount_list);
        if (sb->super_ops && sb->super_ops->sync_fs){
            if (sb->super_ops->sync_fs(sb) < 0)
                ret = OS_ERR_IO;
        }
    }
    write_unlock(&vfs_mgr.namespace_lock);
    write_unlock(&vfs_mgr.mount_lock);
    if (block_flush_all() < 0)
        ret = OS_ERR_IO;
    return ret;
}

int kernel_fstat(int fd, stat_t *stat){
    pcb_t *current = get_current();
    file_t *file = fd_get(current, fd);
    uint64_t file_size = 0;
    if (!file)
        return OS_ERR_BAD_FD;
    stat->block_size = 1;
    if (file->dentry){
        if (file->dentry->flags & DENTRY_BLOCK_DEV){
            block_device_t *dev = file->inode ? file->inode->private_data : NULL;
            if (!dev || !dev->block_size)
                return OS_ERR_IO;
            stat->block_size = dev->block_size;
            stat->mode = S_IFBLK | 0755;
            goto next;
        }else if (file->dentry->flags & DENTRY_CHARACTER_DEV){
            stat->mode = S_IFCHR | 0755;
            goto next;
        }else if (file->dentry->flags & DENTRY_BLOCK_ROOT){
            stat->mode = S_IFDIR | 0755;
            goto next;
        }
    }
    if (file->inode){
        stat->mode = file->inode->mode;
    }else{
        stat->mode = file->file_ops && !file->dentry ? S_IFSOCK : S_IFREG;
    }
next:
    if (file->inode) {
        read_lock(&file->inode->i_meta_lock);
        file_size = file->inode->size;
        read_unlock(&file->inode->i_meta_lock);
    }
    /* A user stat buffer may fault in a lazy heap page. Do that after the
     * inode lock is released. */
    stat->file_size = file_size;
    return 0;
}

int sys_fstat(int fd, stat_t *stat){
    pcb_t *current = get_current();
    if (!user_buffer_accessible(current->cr3, stat, sizeof(*stat), true))
        return OS_ERR_BAD_ADDRESS;
    return kernel_fstat(fd, stat);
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
        if (part->uuid){
            memcpy(uuid_snapshot, part->uuid, sizeof(uuid_snapshot));
            ret = 0;
        } else ret = OS_ERR_BAD_FORMAT;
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
