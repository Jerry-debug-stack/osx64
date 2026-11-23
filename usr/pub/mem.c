#include "ustring.h"
#include "sysapi.h"
#include <stddef.h>
#include <stdint.h>
#include "user_layout.h"

typedef struct block_header {
    uint64_t size;
    struct block_header *next;
    int is_free;
    uint64_t padding;
} block_header_t;

#define HEAP_START USER_HEAP_START
#define HEAP_END   USER_HEAP_END
#define PAGE_SIZE 4096
#define ALIGNMENT 16
#define MIN_BLOCK_SIZE (sizeof(block_header_t) + ALIGNMENT)

_Static_assert(sizeof(block_header_t) % ALIGNMENT == 0,
               "heap payload must retain 16-byte alignment");

/* Only free blocks belong to this list, ordered by their address. */
static block_header_t *free_list;
static void *heap_current = (void *)HEAP_START;

static inline uint64_t align_up(uint64_t size, uint64_t alignment)
{
    return (size + alignment - 1) & ~(alignment - 1);
}

static int valid_request(uint64_t size)
{
    return size != 0 &&
           size <= HEAP_END - HEAP_START - sizeof(block_header_t) -
                   (PAGE_SIZE - 1);
}

static void *sbrk(uint64_t size)
{
    uintptr_t current = (uintptr_t)heap_current;
    if (current > HEAP_END || size > HEAP_END - current)
        return NULL;
    /* The kernel's lazy heap mapper accepts faults only below this break. */
    if (brk((void *)(current + size)) < 0)
        return NULL;
    heap_current = (void *)(current + size);
    return (void *)current;
}

static void insert_free_block(block_header_t *block)
{
    block_header_t *previous = NULL;
    block_header_t *next = free_list;
    while (next && (uintptr_t)next < (uintptr_t)block) {
        previous = next;
        next = next->next;
    }
    block->is_free = 1;
    block->next = next;
    if (previous)
        previous->next = block;
    else
        free_list = block;

    if (next && (uintptr_t)(block + 1) + block->size == (uintptr_t)next) {
        block->size += sizeof(*block) + next->size;
        block->next = next->next;
    }
    if (previous && (uintptr_t)(previous + 1) + previous->size ==
                        (uintptr_t)block) {
        previous->size += sizeof(*block) + block->size;
        previous->next = block->next;
    }
}

static void split_block(block_header_t *block, uint64_t size)
{
    if (block->size - size < MIN_BLOCK_SIZE)
        return;
    block_header_t *remainder = (void *)((char *)(block + 1) + size);
    remainder->size = block->size - size - sizeof(*block);
    block->size = size;
    block->next = NULL;
    insert_free_block(remainder);
}

static void copy_bytes(void *dest, void *source, uint64_t length)
{
    char *to = dest;
    char *from = source;
    while (length) {
        uint32_t chunk = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
        memcpy(to, from, chunk);
        to += chunk;
        from += chunk;
        length -= chunk;
    }
}

static void zero_bytes(void *dest, uint64_t length)
{
    char *to = dest;
    while (length) {
        uint32_t chunk = length > UINT32_MAX ? UINT32_MAX : (uint32_t)length;
        memset(to, 0, chunk);
        to += chunk;
        length -= chunk;
    }
}

void *malloc(uint64_t size)
{
    if (!valid_request(size))
        return NULL;
    uint64_t aligned_size = align_up(size, ALIGNMENT);
    uint64_t total_size = aligned_size + sizeof(block_header_t);

    block_header_t **slot = &free_list;
    while (*slot && (*slot)->size < aligned_size)
        slot = &(*slot)->next;
    if (*slot) {
        block_header_t *block = *slot;
        *slot = block->next;
        block->next = NULL;
        block->is_free = 0;
        split_block(block, aligned_size);
        return block + 1;
    }

    uint64_t extent = align_up(total_size, PAGE_SIZE);
    block_header_t *block = sbrk(extent);
    if (!block)
        return NULL;
    block->size = extent - sizeof(*block);
    block->next = NULL;
    block->is_free = 0;
    split_block(block, aligned_size);
    return block + 1;
}

void free(void *ptr)
{
    if (!ptr)
        return;
    block_header_t *block = (block_header_t *)ptr - 1;
    if (block->is_free)
        return;
    insert_free_block(block);
}

void *realloc(void *ptr, uint64_t size)
{
    if (!ptr)
        return malloc(size);
    if (!size) {
        free(ptr);
        return NULL;
    }
    if (!valid_request(size))
        return NULL;

    block_header_t *block = (block_header_t *)ptr - 1;
    uint64_t aligned_size = align_up(size, ALIGNMENT);
    if (block->size >= aligned_size) {
        split_block(block, aligned_size);
        return ptr;
    }

    uintptr_t adjacent_addr = (uintptr_t)(block + 1) + block->size;
    block_header_t **slot = &free_list;
    while (*slot && (uintptr_t)*slot < adjacent_addr)
        slot = &(*slot)->next;
    if (*slot && (uintptr_t)*slot == adjacent_addr &&
        block->size + sizeof(*block) + (*slot)->size >= aligned_size) {
        block_header_t *adjacent = *slot;
        *slot = adjacent->next;
        block->size += sizeof(*block) + adjacent->size;
        block->next = NULL;
        split_block(block, aligned_size);
        return ptr;
    }

    void *new_ptr = malloc(size);
    if (!new_ptr)
        return NULL;
    copy_bytes(new_ptr, ptr, block->size);
    free(ptr);
    return new_ptr;
}

void *calloc(uint64_t num, uint64_t size)
{
    if (num && size > UINT64_MAX / num)
        return NULL;
    uint64_t total_size = num * size;
    void *ptr = malloc(total_size);
    if (ptr)
        zero_bytes(ptr, total_size);
    return ptr;
}
