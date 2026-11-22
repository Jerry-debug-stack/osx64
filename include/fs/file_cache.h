#ifndef OS_FS_FILE_CACHE_H
#define OS_FS_FILE_CACHE_H

#include <stdint.h>
#include <stdbool.h>
#include "fs/fs.h"

int file_cache_init(void);

/* Return true when the cache handled the read; false means bypass. */
ssize_t file_cache_read(struct file *file, char *buf, size_t count,
                        bool *handled);

/* Update an existing cache after a successful write-through write. */
void file_cache_write(struct file *file, uint64_t offset,
                      const char *buf, size_t count);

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
