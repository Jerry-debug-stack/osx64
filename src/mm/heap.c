#include "const.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "mm/slab.h"

extern MM_MANAGER mm;
extern uint64_t *vir_ptable4;

void init_heap()
{
    mm.nfhp = mm.shp = kmalloc(sizeof(HEAP));
    mm.nfhp->last = mm.nfhp->next = mm.nfhp->nextf = mm.nfhp->lastf = (void*)0;
    mm.nfhp->used = 0;
    mm.he = mm.nfhp->start_addr = HEAP_ADDR_START;
    mm.nfhp->size = HEAP_SIZE_MAX;
}

void *slab_alloc(uint32_t size);
uint8_t slab_free(void *vir_addr);

static void remove_free_heap(HEAP *heap)
{
    if (heap->lastf)
        heap->lastf->nextf = heap->nextf;
    else
        mm.nfhp = heap->nextf;
    if (heap->nextf)
        heap->nextf->lastf = heap->lastf;
    heap->lastf = heap->nextf = NULL;
}

static void insert_free_heap(HEAP *heap)
{
    HEAP *next = mm.nfhp;
    HEAP *last = NULL;
    while (next && next->start_addr < heap->start_addr) {
        last = next;
        next = next->nextf;
    }
    heap->lastf = last;
    heap->nextf = next;
    if (last)
        last->nextf = heap;
    else
        mm.nfhp = heap;
    if (next)
        next->lastf = heap;
}

uint64_t heap_alloc(uint32_t size)
{
    HEAP* heap = mm.nfhp;
    uint64_t aligned_size = ((uint64_t)size + 0xfff) & ~0xfffUL;
    if (!aligned_size || aligned_size > HEAP_SIZE_MAX)
        halt();
    while (heap) {
        if (heap->size >= aligned_size) {
            uint64_t ret = heap->start_addr;
            heap->size -= aligned_size;
            if (heap->size) {
                heap->start_addr += aligned_size;
                HEAP* new = slab_alloc(sizeof(HEAP));
                new->used = 1;
                new->size = aligned_size;
                new->start_addr = ret;
                new->lastf = new->nextf = NULL;
                new->next = heap;
                if (heap->last) {
                    heap->last->next = new;
                    new->last = heap->last;
                    heap->last = new;
                } else {
                    heap->last = new;
                    new->last = (void*)0;
                    mm.shp = new;
                }
            } else {
                heap->size = aligned_size;
                heap->used = 1;
                remove_free_heap(heap);
            }
            if (ret + aligned_size > mm.he) {
                for (uint64_t addr = mm.he; addr < ret + aligned_size; addr += 4096) {
                    uint64_t phy_addr = alloc_page_4k();
                    __put_page_4k_locked(phy_addr, addr, (uint64_t)vir_ptable4, 0, 0);
                }
                mm.he = ret + aligned_size;
            }
            return ret;
        } else
            heap = heap->nextf;
    }
    halt();
}

void heap_free(uint64_t addr)
{
    HEAP* heap = mm.shp;
    while (heap) {
        if (heap->used && heap->start_addr == addr) {
            heap->used = 0;
            if (heap->last && !heap->last->used) {
                HEAP *last = heap->last;
                remove_free_heap(last);
                last->size += heap->size;
                last->next = heap->next;
                if (heap->next)
                    heap->next->last = last;
                slab_free(heap);
                heap = last;
            }
            if (heap->next && !heap->next->used) {
                HEAP *next = heap->next;
                remove_free_heap(next);
                heap->size += next->size;
                heap->next = next->next;
                if (heap->next)
                    heap->next->last = heap;
                slab_free(next);
            }
            insert_free_heap(heap);
            /* Free spans are reused, but mapped pages below mm.he stay in the
             * shared kernel page table. Returning them needs cross-CPU TLB
             * invalidation before their physical frames can be recycled. */
            return;
        } else
            heap = heap->next;
    }
    halt();
}
