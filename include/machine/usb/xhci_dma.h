#ifndef OS_USB_XHCI_DMA_H
#define OS_USB_XHCI_DMA_H

#include <stdint.h>
#include "machine/usb/xhci.h"
#include "machine/usb/xhci_ring.h"

/* One page allocator and direct mapping boundary for controller DMA memory. */
typedef struct xhci_dma_pages {
    uint64_t (*alloc)(uint32_t pages, void *context);
    void (*free)(uint32_t pages, uint64_t physical, void *context);
    void *(*map)(uint64_t physical, void *context);
    void *context;
} xhci_dma_pages_t;

/* Take one or more contiguous 4 KiB DMA pages, checking AC64 and mapping. */
int xhci_dma_take(const xhci_dma_pages_t *ops, uint32_t count, int dma_64bit, uint64_t *physical,
                  void **virtual);

typedef struct xhci_dma_state {
    /* Device context base array and scratchpads. */
    uint64_t dcbaa_physical;
    uint64_t scratch_array_physical;
    uint64_t *dcbaa;
    uint64_t *scratch_array;
    uint16_t scratch_count;
    uint16_t scratch_allocated;
    uint8_t scratch_array_pages;

    /* Command and event ring allocations. */
    uint64_t command_physical;
    uint64_t event_physical;
    uint64_t erst_physical;
    xhci_trb_t *command_page;
    xhci_trb_t *event_page;
    xhci_erst_entry_t *erst_page;
    xhci_command_ring_t command_ring;
    xhci_event_ring_t event_ring;
    void *event_context; /* owner for asynchronous Slot event dispatch */
} xhci_dma_state_t;

/* Build DCBAA, scratchpads, and command/event rings. No register points at them until the
 * caller writes DCBAAP after this function succeeds. */
int xhci_dma_alloc(const xhci_caps_t *caps, const xhci_dma_pages_t *pages, xhci_dma_state_t *state);
/* Only before DCBAAP publication or after HCHalted confirms DMA stopped. */
void xhci_dma_release_halted(const xhci_dma_pages_t *pages, xhci_dma_state_t *state);

#endif
