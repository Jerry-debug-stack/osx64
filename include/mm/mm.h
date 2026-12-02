#ifndef OS_MM_H
#define OS_MM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

void put_page_4k(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint8_t type);
int unmap_page_4k(uint64_t vir_addr, uint64_t ptable_vir);
/* Sparse range unmap: skip absent page-table branches. End is exclusive. */
void unmap_user_range(uint64_t start, uint64_t end, uint64_t ptable_vir);
void __put_page_4k_locked(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint8_t type, uint64_t usr_define);
int exist_page_4k(uint64_t vir_addr, uint64_t ptable_vir);
void rm_page_4k(uint64_t vir_addr, uint64_t ptable_vir);
void put_page_2M(uint64_t phy_addr, uint64_t vir_addr, uint64_t ptable_vir, uint64_t flags);

void free_ptable_and_mem(uint64_t pml4_vir);
/* On failure, dest contains a partial copy; caller frees it. */
int copy_pagetable_and_mem(uint64_t dest,uint64_t source);
/* Return the leaf PTE for a present user page, or NULL. Callers changing it
 * synchronize with other page-table writers and invalidate stale TLBs. */
uint64_t *user_page_pte(uint64_t cr3, uint64_t address);

/* Caller holds mm.lock, except during the single-CPU init_mm phase. */
uint64_t alloc_page_4k(void);
/* The MRT also holds references for pages mapped by more than one owner.
 * Callers of decrease_reference_page_4k hold mm.lock. */
uint8_t decrease_reference_page_4k(uint64_t addr);
/* Adds one reference to an allocated page, or fails before 8-bit overflow. */
int retain_page_4k(uint64_t addr);

uint64_t alloc_n_pages_4k(uint32_t n);
/* Contiguous physical pages whose entire range is addressable by 32-bit DMA. */
uint64_t alloc_n_pages_4k_dma32(uint32_t n);
void free_n_pages_4k(uint32_t n, uint64_t addr);
/* Free physical 4 KiB pages at one instant; excludes slab reclaimability. */
uint64_t mm_free_pages_snapshot(void);

/* The single boot payload is retained until init has mounted its RAMFS. */
int boot_module_first(uint32_t *start, uint32_t *end);

void* kmalloc(uint32_t size);
void kfree(void* vir_addr);

bool user_buffer_accessible(uint64_t cr3, const void *buffer,
                            size_t length, bool writable);
bool user_cstring_accessible(uint64_t cr3, const char *string,
                             size_t max_bytes);

uint64_t io_remap(uint64_t phy_addr, size_t size);
void io_unmap(uint64_t vir_addr, size_t size);

#endif
