#ifndef OS_FS_H
#define OS_FS_H

#include <stdbool.h>
#include "lib/safelist.h"
#include "lib/atomic.h"
#include "fs/fcntl.h"

#define DENTRY_CACHE_SIZE   1024
#define MAX_NAME 255
/* Current readdir callbacks return one record per call. The largest record
 * includes the flexible name, NUL byte, and backend metadata. */
#define VFS_DIRENT_MAX_BYTES (sizeof(struct dirent) + MAX_NAME + 1)
#define __user
typedef int64_t ssize_t;
typedef int64_t loff_t; 
typedef loff_t off_t;

typedef struct inode {
    uint64_t            ino;
    uint32_t            mode;
    uint64_t            size;
    struct super_block *sb;
    atomic_t            refcount;      // file / dentry 等活跃引用
    atomic_t            link_count;
    struct inode_operations *inode_ops;
    bool                deleting;      // unlink后
    void               *private_data;
    void               *fifo_data;
    struct file_cache  *data_cache;
    /* ========== 两锁模型 ========== */
    /*
     * 1 结构锁（保护 size / truncate / setattr）
     * 读锁：
     *      read / write
     * 写锁：
     *      truncate
     *      setattr(size)
     */
    rwlock_t            i_meta_lock;
    /*
     *  2 数据写锁（保证单写）
     * 读操作不需要
     * write/truncate 需要
     */
    mutex_t             i_data_lock;
    list_head_t    lru_node;
    struct file_operations *default_file_ops;
} inode_t;

#define DENTRY_FLAG_MOUNTPOINT          (0x1<<0)
#define DENTRY_FLAG_MOUNT_IN_PROGRESS   (0x1<<1)
#define DENTRY_BLOCK_ROOT               (0x1<<2)
#define DENTRY_BLOCK_DEV                (0x1<<3)
#define DENTRY_CHARACTER_DEV            (0x1<<4)

typedef struct dentry {
    char               *name;
    struct inode       *inode;
    struct dentry      *parent;
    list_head_t         child_list;
    list_head_t         child_list_item;
    /* 1 表示在缓存队列中或正由淘汰线程处理；缓存计数包含这两种状态。 */
    list_head_t         cache_list_item;
    atomic_t            in_cache_list;
    /* 标志位 */
    uint64_t            flags;
    /* 引用计数 */
    atomic_t            refcount;
    /* 状态 */
    bool                deleted;
    struct super_block *mounted_here;
    struct super_block *in_mnt;
} dentry_t;

typedef struct super_block {
    int             fs_type;
    atomic_t        fs_ref;
    rwlock_t        sb_lock;
    void            *private_data;
    struct super_operations *super_ops;
    struct dentry   *root;          // 挂载根 dentry
    struct dentry   *mountpoint;    // 挂载点 dentry（如果已挂载）
    struct partition *part;         // 关联的分区（如果有）
    list_head_t      mount_list;    // 全局挂载链表
} super_block_t;

typedef struct file {
    struct inode   *inode;
    struct dentry  *dentry;
    struct file_operations *file_ops;
    void            *private_data;
    uint64_t        pos;
    atomic_t        refcount;
    int             flags;
    bool            backend_open_pending;
    bool            fifo_counted;
    mutex_t         lock;
} file_t;

typedef struct fd_entry {
    file_t *file;
    uint8_t flags;
} fd_entry_t;

#define ATTR_SIZE      0x0001
#define ATTR_MODE      0x0002
#define ATTR_ATIME     0x0004
#define ATTR_MTIME     0x0008

#define OS_UTIME_NOW   (-2)
#define OS_UTIME_OMIT  (-1)

typedef struct k_timespec {
    int64_t sec;
    int64_t nsec;
} k_timespec_t;

typedef struct iattr {
    unsigned int ia_valid;   /* 哪些字段有效 */
    uint32_t     ia_mode;
    int64_t      ia_atime_sec;
    int64_t      ia_mtime_sec;
    uint32_t     ia_atime_nsec;
    uint32_t     ia_mtime_nsec;
    //kuid_t       ia_uid;
    //kgid_t       ia_gid;
    loff_t       ia_size;
    //struct timespec64 ia_atime;
    //struct timespec64 ia_mtime;
    //struct timespec64 ia_ctime;
} iattr_t;

typedef struct super_operations {
    /* A NULL result must set an OS_ERR_* cause through error. */
    inode_t *(*read_root_inode)(struct super_block *sb, int *error);
    /* 写回整个 superblock */
    int (*write_super)(struct super_block *sb);
    /* 同步所有数据 */
    int (*sync_fs)(struct super_block *sb);
    /* 释放 superblock */
    void (*put_super)(struct super_block *sb);
} super_operations_t;

typedef struct inode_operations {
    /* 目录操作 */
    /* lookup: 0 找到，1 不存在，-1 读取或分配失败。 */
    int (*lookup)(struct inode *dir, struct dentry *dentry);
    int (*create)(struct inode *dir, struct dentry *dentry, int mode);
    int (*unlink)(struct inode *dir, struct dentry *dentry);
    int (*link)(struct inode *dir, struct inode *target, const char *name);
    int (*symlink)(struct inode *dir, struct dentry *dentry, const char *target);
    ssize_t (*readlink)(struct inode *inode, char *buf, size_t size);
    int (*mkdir)(struct inode *dir, struct dentry *dentry, int mode);
    int (*mknod)(struct inode *dir, struct dentry *dentry, int mode,
                 uint32_t rdev);
    int (*rmdir)(struct inode *dir, struct dentry *dentry);
    int (*delete)(struct inode *dir);
    int (*rename)(struct inode *old_dir, struct dentry *old_dentry,struct inode *new_dir, const char *new_name);
    /* 属性修改 */
    int (*setattr)(struct inode *inode, struct iattr *attr);
} inode_operations_t;

#define VFS_LOOKUP_FOUND    0
#define VFS_LOOKUP_MISSING  1
#define VFS_LOOKUP_ERROR   -1

typedef struct file_operations {
    int     (*open)(struct inode *inode, struct file *file);
    int     (*release)(struct inode *inode, struct file *file);
    /* Backend reads into a kernel buffer; sys_read copies to userspace. */
    ssize_t (*read)(struct file *file, char *buf,
                    size_t len, int64_t *ppos);
    ssize_t (*write)(struct file *file, const char __user *buf,
                     size_t len, int64_t *ppos);
    int     (*fsync)(struct file *file);
    /* Query readiness without sleeping or touching user memory. */
    unsigned (*poll)(struct file *file);
    /* Write at most count bytes: positive d_reclen, zero EOF, negative OS_ERR_*. */
    int     (*readdir)(struct file *file, struct dirent *dirp, unsigned int count);
} file_operations_t;

/*
 * VFS lock hierarchy: mount_lock -> namespace_lock -> inode locks.
 *
 * mount_lock:
 *   Protects the mount tree, mount/dentry transitions, and the lifetime of
 *   super_block objects. Mount and unmount take it for write. Operations that
 *   use dentry->in_mnt after namespace_lock is released must hold mount_lock
 *   for read (or pin the super_block with sb_get) until they are done.
 *
 * namespace_lock:
 *   Protects dentry tree lookup/mutation and dentry cache eviction. Lookup
 *   takes it for read; create/unlink/link/rename/mount take it for write.
 *   It prevents namespace changes, but it does NOT by itself pin a
 *   super_block. Never acquire mount_lock while holding namespace_lock.
 */
typedef struct vfs_manager {
    spin_list_head_t mount_list;
    spin_list_head_t inode_list;
    spin_list_head_t dentry_cache_list;
    rwlock_t mount_lock;
    atomic_t dentry_cache_num;
    rwlock_t namespace_lock;
    dentry_t *root;
} vfs_manager_t;

extern vfs_manager_t vfs_mgr;

typedef struct stat {
    /* Existing fields keep their old meaning; new fields are appended. */
    uint64_t block_size;
    uint64_t file_size;
    uint32_t mode;
    uint32_t _pad0;
    uint64_t dev;
    uint64_t ino;
    uint64_t rdev;
    uint64_t blksize;
    uint64_t blocks;
    int64_t  atime_sec;
    int64_t  mtime_sec;
    int64_t  ctime_sec;
    uint32_t nlink;
    uint32_t uid;
    uint32_t gid;
    uint32_t atime_nsec;
    uint32_t mtime_nsec;
    uint32_t ctime_nsec;
    uint32_t _pad1;
} stat_t;

/* 从零引用的子项取得引用时，调用者须持有 namespace_lock。 */
void dentry_get(dentry_t *dentry);
void dentry_put(dentry_t *dentry);
void dentry_delete(dentry_t *dentry);
static inline void inode_get(inode_t *inode)
{
    atomic_inc(&inode->refcount);
}
void inode_put(inode_t *inode);
static inline void sb_get(super_block_t *sb)
{
    if (sb)
        atomic_inc(&sb->fs_ref);
}
static inline void sb_put(super_block_t *sb)
{
    if (sb)
        atomic_dec(&sb->fs_ref);
}
static inline void getin_cwd(dentry_t *dentry){
    sb_get(dentry->in_mnt);
    dentry_get(dentry);
}
static inline void exit_cwd(dentry_t *dentry){
    /* Keep the mount busy through dentry_put, which may free dentry. */
    super_block_t *sb = dentry->in_mnt;
    dentry_put(dentry);
    sb_put(sb);
}
dentry_t *dentry_create(const char *name,inode_t *inode);
/* Caller serializes namespace changes. The child holds a parent reference. */
void dentry_set_parent(dentry_t *parent, dentry_t *child);

/*
 * sys_open()/sys_openat() pins dentry->in_mnt while opening.  The returned
 * file owns one
 * super_block reference; vfs_close() releases exactly that reference.
 */
int sys_open(const char *path, int flags, int mode);
int sys_openat(int dirfd, const char *path, int flags, int mode);
int sys_fstatat(int dirfd, const char *path, stat_t *stat, int flags);
int sys_fchmod(int fd, int mode);
int sys_mknodat(int dirfd, const char *path, int mode, uint32_t rdev);
int sys_mknod(const char *path, int mode, uint32_t rdev);
int sys_utimensat(int dirfd, const char *path, const k_timespec_t *times,
                  int flags);
int sys_futimens(int fd, const k_timespec_t *times);
int sys_unlinkat(int dirfd, const char *path, int flags);
int sys_mkdirat(int dirfd, const char *path, int mode);
int sys_rmdirat(int dirfd, const char *path);
int sys_renameat(int olddirfd, const char *oldpath,
                 int newdirfd, const char *newpath);
int sys_faccessat(int dirfd, const char *path, int mode, int flags);
int sys_access(const char *path, int mode);
int sys_linkat(int olddirfd, const char *oldpath,
               int newdirfd, const char *newpath, int flags);
int sys_symlinkat(const char *target, int newdirfd, const char *linkpath);
int sys_readlinkat(int dirfd, const char *path, char *buf, size_t size);
ssize_t sys_read(int fd, char *buf, size_t count);
ssize_t kernel_read(int fd, char *buf, size_t count);
int sys_fstat(int fd, stat_t *stat);
int kernel_fstat(int fd, stat_t *stat);
ssize_t sys_write(int fd, const char *buf, size_t count);
ssize_t kernel_write(int fd, const char *buf, size_t count);
int sys_close(int fd);
off_t sys_lseek(int fd, off_t offset, int whence);
int sys_mkdir(const char *path, int mode);
int sys_rmdir(const char *path);
int sys_unlink(const char *path);
int sys_link(const char *old_path, const char *new_path);
int sys_symlink(const char *target, const char *link_path);
int sys_readlink(const char *path, char *buf, size_t size);
/* Same readlink semantics, with a kernel destination buffer. */
int kernel_readlink(const char *path, char *buf, size_t size);
int sys_lstat(const char *path, stat_t *stat);
int sys_chdir(const char *path);
int sys_ftruncate(int fd, off_t length);
int sys_truncate(const char *path, off_t length);
int sys_rename(const char *oldpath, const char *newpath);
int sys_sync(void);
int sys_dup(int oldfd);
int sys_dup2(int oldfd, int newfd);
int sys_getcwd(char *buf, size_t size);
int sys_mount(const char *dev_path,const char *to_path);
int sys_umount(const char *target_path);
int sys_reload_partition(char *target);
int sys_getdents(int fd, void __user *dirp, size_t count);

#include "fs/block.h"

int vfs_mount(partition_t *part, const char *target_path, int fstype);
int vfs_promote_system_root(void);
int sys_umount(const char *target_path);
/*
 * vfs_lookup*() takes namespace_lock internally for the walk and returns a
 * dentry reference. It does not pin the dentry's super_block. A caller that
 * uses dentry->in_mnt after the walk must hold mount_lock for read, or
 * sb_get() the target super_block before releasing that protection.
 */
dentry_t *vfs_lookup(dentry_t *start,const char *target_path);
dentry_t *vfs_lookup_status(dentry_t *start, const char *target_path,
                            int *status);
dentry_t *__vfs_lookup_locked(dentry_t *start,const char *target_path);
super_block_t *super_block_create(partition_t *device,int fstype);

#endif
