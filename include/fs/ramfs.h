#ifndef OS_RAMFS_H
#define OS_RAMFS_H

#include "fs/fs.h"

/* In-memory inode shared by hard-link names. */
typedef struct ramfs_node {
    uint64_t ino;
    int mode;
    atomic_t link_count;     /* The superblock holds the root's initial link. */
    unsigned int inode_refs; /* Protected by the superblock lock. */
    struct inode *vfs_inode;
    struct list_head hash_list;

    /* Regular-file data and timestamps. */
    void *data;
    size_t data_size;
    size_t file_size;
    int64_t atime_sec;
    int64_t mtime_sec;
    int64_t ctime_sec;

    /* Directory entries use stable, monotonically increasing cookies. */
    struct list_head dir_entries;
    uint64_t next_dir_cookie;
    spinlock_t lock; /* Protects mutable node contents. */
} ramfs_node_t;

/* A name in one RAMFS directory. */
typedef struct ramfs_dirent {
    char *name;
    uint64_t ino;
    uint64_t cookie;
    struct list_head list;
} ramfs_dirent_t;

/* Superblock-owned inode list and allocator. */
typedef struct ramfs_sb_info {
    struct list_head node_list;
    spinlock_t lock;
    uint64_t next_ino;
} ramfs_sb_info_t;

// 声明全局操作表
extern struct super_operations ramfs_super_ops;
extern struct inode_operations ramfs_inode_ops;
extern struct file_operations ramfs_file_ops;

#endif
