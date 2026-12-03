#ifndef OS_USB_XHCI_RING_H
#define OS_USB_XHCI_RING_H

#include <stddef.h>
#include <stdint.h>

/* One 4 KiB command ring segment: 255 command TRBs and one Link TRB. */
#define XHCI_COMMAND_TRBS 255u
#define XHCI_COMMAND_CAPACITY (XHCI_COMMAND_TRBS - 1u)
#define XHCI_TRB_TYPE_LINK 6u
#define XHCI_TRB_TYPE_NORMAL 1u
#define XHCI_TRB_TYPE_NOOP_TRANSFER 8u
#define XHCI_TRB_TYPE_SETUP_STAGE 2u
#define XHCI_TRB_TYPE_DATA_STAGE 3u
#define XHCI_TRB_TYPE_STATUS_STAGE 4u
#define XHCI_TRB_CYCLE 1u
#define XHCI_TRB_TOGGLE_CYCLE 2u
#define XHCI_EVENT_TRBS 256u
#define XHCI_TRB_TYPE_NOOP_COMMAND 23u
#define XHCI_TRB_TYPE_ENABLE_SLOT 9u
#define XHCI_TRB_TYPE_DISABLE_SLOT 10u
#define XHCI_TRB_TYPE_ADDRESS_DEVICE 11u
#define XHCI_TRB_TYPE_CONFIGURE_ENDPOINT 12u
#define XHCI_TRB_TYPE_EVALUATE_CONTEXT 13u
#define XHCI_TRB_TYPE_RESET_ENDPOINT 14u
#define XHCI_TRB_TYPE_STOP_ENDPOINT 15u
#define XHCI_TRB_TYPE_SET_TR_DEQUEUE_POINTER 16u
#define XHCI_TRB_TYPE_COMMAND_COMPLETION 33u
#define XHCI_TRB_TYPE_TRANSFER_EVENT 32u
#define XHCI_TRB_TYPE_PORT_STATUS_CHANGE 34u
#define XHCI_COMPLETION_SUCCESS 1u
#define XHCI_COMPLETION_USB_TRANSACTION_ERROR 4u
#define XHCI_COMPLETION_STALL_ERROR 6u
#define XHCI_COMPLETION_SHORT_PACKET 13u
#define XHCI_COMPLETION_CONTEXT_STATE_ERROR 19u
#define XHCI_COMPLETION_STOPPED 26u
#define XHCI_COMPLETION_STOPPED_LENGTH_INVALID 27u
#define XHCI_COMPLETION_STOPPED_SHORT_PACKET 28u

typedef struct xhci_trb {
    uint64_t parameter;
    uint32_t status;
    uint32_t control;
} xhci_trb_t;

typedef struct xhci_command_ring {
    xhci_trb_t *trbs;
    uint64_t physical;
    uint16_t enqueue;
    uint16_t dequeue;
    uint16_t outstanding;
    uint8_t cycle;
} xhci_command_ring_t;

typedef struct xhci_erst_entry {
    uint64_t segment_base;
    uint32_t segment_size;
    uint32_t reserved;
} xhci_erst_entry_t;

/* These entries are consumed directly by the xHCI controller. */
_Static_assert(sizeof(xhci_trb_t) == 16, "xHCI TRB layout");
_Static_assert(offsetof(xhci_trb_t, control) == 12, "xHCI TRB control offset");
_Static_assert(sizeof(xhci_erst_entry_t) == 16, "xHCI ERST entry layout");

typedef struct xhci_event_ring {
    xhci_trb_t *trbs;
    uint64_t physical;
    uint16_t dequeue;
    uint8_t cycle;
} xhci_event_ring_t;

/* Caller owns an aligned DMA page and keeps it alive until the HC is halted. */
int xhci_command_ring_init(xhci_command_ring_t *ring, xhci_trb_t *page, uint64_t physical,
                           int dma_64bit);
/* Returns the physical address that a Command Completion Event must report. */
int xhci_command_ring_enqueue(xhci_command_ring_t *ring, const xhci_trb_t *command,
                              uint64_t *physical);
/* Completions are consumed in submission order; unexpected pointers fail. */
int xhci_command_ring_retire(xhci_command_ring_t *ring, uint64_t physical);

/* The ERST allocation must cover at least 64 bytes, even for one entry. */
int xhci_event_ring_init(xhci_event_ring_t *ring, xhci_trb_t *page, uint64_t physical,
                         xhci_erst_entry_t *erst, uint64_t erst_physical, int dma_64bit);
/* 0 = empty, 1 = event copied, -1 = invalid arguments. */
int xhci_event_ring_poll(xhci_event_ring_t *ring, xhci_trb_t *event);
/* First unprocessed event location for the caller's ERDP update. */
uint64_t xhci_event_ring_dequeue_phys(const xhci_event_ring_t *ring);

#endif
