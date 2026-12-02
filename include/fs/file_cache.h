#ifndef OS_FS_FILE_CACHE_H
#define OS_FS_FILE_CACHE_H

#include <stdint.h>
#include <stdbool.h>
#include "fs/fs.h"

typedef struct file_page file_page_t;

int file_cache_init(void);

/* ext2 regular data uses resident 4 KiB pages; other files bypass. */
ssize_t file_cache_read(struct file *file, char *buf, size_t count,
                        bool *handled);

/* Caller holds the inode data and metadata write locks. */
ssize_t file_cache_write(struct file *file, uint64_t offset,
                         const char *buf, size_t count);
/* A mapping holds this pin until its PTE has been removed. */
int file_cache_pin_page(struct file *file, uint64_t index, file_page_t **page);
void file_cache_unpin_page(file_page_t *page);
void file_cache_retain_page(file_page_t *page);
void *file_cache_page_data(file_page_t *page);
int file_cache_page_write_begin(file_page_t *page);
void file_cache_page_write_end(file_page_t *page);
int file_cache_page_fault_write(file_page_t *page, uint64_t *pte);
void file_cache_page_wait_thaw(file_page_t *page);
void file_cache_page_freeze(file_page_t *page);
void file_cache_page_wait_writers(file_page_t *page);
void file_cache_page_thaw(file_page_t *page);
void file_cache_resize(inode_t *inode, uint64_t old_size,
                       uint64_t new_size);
int file_cache_flush_inode_locked(inode_t *inode);
int file_cache_flush_inode(inode_t *inode);
int file_cache_flush_all(bool aged_only);
int file_cache_flush_super(super_block_t *sb);
/* The USB disk is permanently offline. Drop unreachable file pages and
 * release orphan inodes whose failed writeback can never be retried. */
uint64_t file_cache_discard_offline_disk(block_device_t *disk);

void file_cache_invalidate(inode_t *inode);
void file_cache_invalidate_all(void);
void file_cache_inode_release(inode_t *inode);

void file_cache_get_limits(uint64_t *limit, uint64_t *single_file);
int file_cache_set_limits(uint64_t limit, uint64_t single_file);
void file_cache_get_stats(uint64_t *bytes, uint64_t *files,
                          uint64_t *hits, uint64_t *misses,
                          uint64_t *bypass_budget, uint64_t *bypass_large,
                          uint64_t *load_failures, uint64_t *invalidations);

#endif
