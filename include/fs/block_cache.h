#ifndef OS_BLOCK_CACHE_H
#define OS_BLOCK_CACHE_H

#include <stdint.h>
#include <stdbool.h>

struct block_device;

#define BLOCK_CACHE_DATA_LIMIT_BYTES (256ULL * 1024 * 1024)
#define BLOCK_CACHE_DIRTY_LIMIT_BYTES (64ULL * 1024 * 1024)
#define BLOCK_CACHE_DIRTY_AGE_NS (5ULL * 1000000000)

/* Writeback is the default. The boot command line can select read or off. */
enum block_cache_mode {
    BLOCK_CACHE_OFF = 0,
    BLOCK_CACHE_READ = 1,
    BLOCK_CACHE_WRITEBACK = 2,
};
#define BLOCK_CACHE_DEFAULT BLOCK_CACHE_WRITEBACK

void block_cache_set_mode(enum block_cache_mode mode);
enum block_cache_mode block_cache_get_mode(void);
typedef struct block_cache_stats {
    uint64_t bytes;
    uint64_t dirty_bytes;
    uint64_t hits;
    uint64_t misses;
    uint64_t read_fill_blocks;
    uint64_t read_fill_commands;
    uint64_t writeback_blocks;
    uint64_t writeback_commands;
    uint64_t writeback_errors;
} block_cache_stats_t;
void block_cache_get_stats(block_cache_stats_t *out);
void block_cache_init(void);
void block_cache_worker(void);
bool block_cache_eligible(struct block_device *disk);

/* Caller has admitted I/O on disk and validated the physical LBA range. */
int block_cache_read(struct block_device *disk, uint64_t lba,
                     uint32_t count, void *buffer);
int block_cache_write(struct block_device *disk, uint64_t lba,
                      uint32_t count, const void *buffer);
/* Caller serializes flushes for this disk and has admitted device I/O. */
int block_cache_submit_dirty(struct block_device *disk);
void block_cache_finish_flush(struct block_device *disk, bool success);
bool block_cache_has_dirty(struct block_device *disk);
bool block_cache_range_dirty(struct block_device *disk, uint64_t lba,
                             uint32_t count);
void block_cache_invalidate(struct block_device *disk, uint64_t lba,
                            uint32_t count);
/* Called only after the disk is offline; returns the number of lost dirty blocks. */
uint64_t block_cache_forget_disk(struct block_device *disk);

#endif
