#ifndef OS_SLAB_H
#define OS_SLAB_H

#include "page_pool.h"

#define SLAB_START_32 (((uint64_t)SLAB_START_ID_IN_PML4 - 256) << 39) + VIRTUAL_ADDR_0
#define SLAB_START_64 (SLAB_START_32 + (1UL << 39))
#define SLAB_START_128 (SLAB_START_64 + (1UL << 39))
#define SLAB_START_256 (SLAB_START_128 + (1UL << 39))
#define SLAB_START_512 (SLAB_START_256 + (1UL << 39))

#define SLAB_START_1024 (SLAB_START_512 + (1UL << 39))
#define SLAB_START_2048 (SLAB_START_1024 + (1UL << 39))

#define HEAP_ADDR_START (SLAB_START_2048 + (1UL << 39))
#define HEAP_SIZE_MAX (1UL << 39)

#define IO_REMAP_START (HEAP_ADDR_START + HEAP_SIZE_MAX)
#define IO_REMAP_END (IO_REMAP_START + HEAP_SIZE_MAX)

typedef struct SLab {
    uint8_t next_free;
    uint8_t free_count;
    uint8_t bitmap[16];
} SLAB;

typedef struct SlabInfo {
    uint64_t area_start_addr;
    uint16_t object_size;
    uint16_t usable_slot_count;
} SLAB_INFO;

typedef struct SlabMiddle {
    struct SlabMiddle *next;
    struct SlabMiddle *prev;
    uint32_t free_count;
    uint32_t next_free;
    uint32_t id;
    uint8_t bitmap[32];
} SLAB_MIDDLE;

#endif
