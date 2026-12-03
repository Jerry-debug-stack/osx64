#include "const.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "mm/slab.h"

extern MM_MANAGER mm;
extern uint64_t *vir_ptable4;

void init_heap()
{
    mm.free_heap_head = mm.heap_head = kmalloc(sizeof(HEAP));
    mm.free_heap_head->prev = mm.free_heap_head->next = mm.free_heap_head->next_free =
        mm.free_heap_head->prev_free = (void *)0;
    mm.free_heap_head->used = 0;
    mm.heap_mapped_end = mm.free_heap_head->start_addr = HEAP_ADDR_START;
    mm.free_heap_head->size = HEAP_SIZE_MAX;
}

void *slab_alloc(uint32_t size);
uint8_t slab_free(void *vir_addr);

static void remove_free_heap(HEAP *heap)
{
    if (heap->prev_free)
        heap->prev_free->next_free = heap->next_free;
    else
        mm.free_heap_head = heap->next_free;
    if (heap->next_free)
        heap->next_free->prev_free = heap->prev_free;
    heap->prev_free = heap->next_free = NULL;
}

static void insert_free_heap(HEAP *heap)
{
    HEAP *next = mm.free_heap_head;
    HEAP *last = NULL;
    while (next && next->start_addr < heap->start_addr) {
        last = next;
        next = next->next_free;
    }
    heap->prev_free = last;
    heap->next_free = next;
    if (last)
        last->next_free = heap;
    else
        mm.free_heap_head = heap;
    if (next)
        next->prev_free = heap;
}

uint64_t heap_alloc(uint32_t size)
{
    HEAP *heap = mm.free_heap_head;
    uint64_t aligned_size = ((uint64_t)size + 0xfff) & ~0xfffUL;
    if (!aligned_size || aligned_size > HEAP_SIZE_MAX)
        halt();
    while (heap) {
        if (heap->size >= aligned_size) {
            uint64_t ret = heap->start_addr;
            heap->size -= aligned_size;
            if (heap->size) {
                heap->start_addr += aligned_size;
                HEAP *new = slab_alloc(sizeof(HEAP));
                new->used = 1;
                new->size = aligned_size;
                new->start_addr = ret;
                new->prev_free = new->next_free = NULL;
                new->next = heap;
                if (heap->prev) {
                    heap->prev->next = new;
                    new->prev = heap->prev;
                    heap->prev = new;
                } else {
                    heap->prev = new;
                    new->prev = (void *)0;
                    mm.heap_head = new;
                }
            } else {
                heap->size = aligned_size;
                heap->used = 1;
                remove_free_heap(heap);
            }
            if (ret + aligned_size > mm.heap_mapped_end) {
                for (uint64_t addr = mm.heap_mapped_end; addr < ret + aligned_size; addr += 4096) {
                    uint64_t phy_addr = alloc_page_4k();
                    __put_page_4k_locked(phy_addr, addr, (uint64_t)vir_ptable4, 0, 0);
                }
                mm.heap_mapped_end = ret + aligned_size;
            }
            return ret;
        } else
            heap = heap->next_free;
    }
    halt();
}

void heap_free(uint64_t addr)
{
    HEAP *heap = mm.heap_head;
    while (heap) {
        if (heap->used && heap->start_addr == addr) {
            heap->used = 0;
            if (heap->prev && !heap->prev->used) {
                HEAP *last = heap->prev;
                remove_free_heap(last);
                last->size += heap->size;
                last->next = heap->next;
                if (heap->next)
                    heap->next->prev = last;
                slab_free(heap);
                heap = last;
            }
            if (heap->next && !heap->next->used) {
                HEAP *next = heap->next;
                remove_free_heap(next);
                heap->size += next->size;
                heap->next = next->next;
                if (heap->next)
                    heap->next->prev = heap;
                slab_free(next);
            }
            insert_free_heap(heap);
            /* Free spans are reused, but mapped pages below mm.heap_mapped_end stay in the
             * shared kernel page table. Returning them needs cross-CPU TLB
             * invalidation before their physical frames can be recycled. */
            return;
        } else
            heap = heap->next;
    }
    halt();
}
