#ifndef OS_MM_TLB_TRANSACTION_H
#define OS_MM_TLB_TRANSACTION_H

#include <stddef.h>
#include <stdint.h>

/* Addresses are page aligned. cr3 is the kernel-linear PML4 pointer, as in
 * pcb_t. The caller has already changed the PTEs before publishing. */
typedef struct tlb_invalidation {
    uint64_t cr3;
    uint64_t address;
} tlb_invalidation_t;

void tlb_transaction_init(void);
void tlb_safe_point(void);
void tlb_transaction_begin(const tlb_invalidation_t *pages, size_t count);
void tlb_transaction_end(void);

#endif
