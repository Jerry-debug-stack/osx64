#ifndef OS_USB_XHCI_DEVICE_H
#define OS_USB_XHCI_DEVICE_H

#include "machine/usb/xhci_dma.h"

#define XHCI_BULK_DATA_BYTES (32u * 1024u)
/* Eight data pages plus up to seven pages to avoid a 64 KiB TRB crossing. */
#define XHCI_BULK_DATA_ALLOC_PAGES 15u

/* DMA pages are private to one enabled slot. Reclaim only after Disable Slot
 * completes or HCHalted confirms that the controller has stopped DMA. */
typedef struct xhci_device_dma {
    uint64_t output_physical;
    uint64_t input_physical;
    uint64_t ep0_physical;
    uint64_t data_physical;
    uint64_t data_allocation_physical;
    uint64_t bulk_in_physical;
    uint64_t bulk_out_physical;
    uint64_t interrupt_in_physical;
    uint64_t interrupt_data_physical;
    uint32_t *output;
    uint32_t *input;
    xhci_trb_t *ep0;
    uint8_t *data;
    xhci_trb_t *bulk_in;
    xhci_trb_t *bulk_out;
    xhci_trb_t *interrupt_in;
    uint8_t *interrupt_data;
    uint8_t bulk_in_dci;
    uint8_t bulk_out_dci;
    uint8_t speed_id;
    uint8_t root_port;
    uint32_t route_string;
    uint8_t tt_hub_slot;
    uint8_t tt_port;
    int (*clear_tt_bulk)(void *context, uint8_t dci);
    void *tt_clear_context;
    uint16_t bulk_enqueue[2]; /* index 0=OUT, 1=IN */
    uint8_t bulk_cycle[2];
    uint8_t bulk_pending; /* both endpoints share the data DMA buffer */
    uint8_t bulk_pending_dci; /* endpoint to stop if its TD remains pending */
    uint8_t bulk_stalled_dci; /* matched STALL event; TD still belongs to HC */
    uint16_t bot_data_actual; /* data phase length retained for a CSW retry */
    uint8_t interrupt_in_dci;
    uint8_t interrupt_pending;
    uint16_t interrupt_enqueue;
    uint8_t interrupt_cycle;
    uint16_t ep0_enqueue;
    uint8_t ep0_cycle;
    uint8_t ep0_pending;
} xhci_device_dma_t;

typedef struct xhci_ep0_transfer {
    uint64_t data_trb;
    uint64_t status_trb;
    uint16_t requested;
    uint16_t actual;
    uint8_t complete;
    uint8_t short_seen;
} xhci_ep0_transfer_t;

typedef struct xhci_bulk_transfer {
    uint64_t trb_physical;
    uint16_t requested;
    uint16_t actual;
    uint8_t in;
    uint8_t complete;
} xhci_bulk_transfer_t;

typedef struct xhci_hub_interrupt_transfer {
    uint64_t trb_physical;
    uint16_t requested;
    uint16_t actual;
    uint8_t complete;
} xhci_hub_interrupt_transfer_t;

/* Standard low/full/high/SuperSpeed IDs 1–4 root-port contexts. */
int xhci_device_alloc_root(const xhci_caps_t *caps,
                           const xhci_dma_pages_t *pages,
                           uint8_t port, uint8_t slot, uint8_t speed_id,
                           xhci_device_dma_t *device);
/* Keep the original SuperSpeed-specific entry for existing callers/tests. */
int xhci_device_alloc_usb3_root(const xhci_caps_t *caps,
                                const xhci_dma_pages_t *pages,
                                uint8_t port, uint8_t slot,
                                xhci_device_dma_t *device);
/* Before Address Device, target one downstream port of a USB2 Hub directly
 * attached to the root. TT fields are needed only for LS/FS via an HS Hub. */
int xhci_device_route_usb2_child(const xhci_caps_t *caps,
                                 xhci_device_dma_t *device,
                                 uint8_t parent_hub_slot,
                                 uint8_t parent_hub_speed,
                                 uint8_t downstream_port);
void xhci_device_release_halted(const xhci_dma_pages_t *pages,
                                xhci_device_dma_t *device);
/* Caller has consumed a successful Disable Slot Completion and removed the
 * DCBAA entry; the controller may continue running for other slots. */
void xhci_device_release_disabled(const xhci_dma_pages_t *pages,
                                  xhci_device_dma_t *device);
/* Allocate a receive page only after Address Device has succeeded. */
int xhci_device_alloc_data(const xhci_caps_t *caps,
                           const xhci_dma_pages_t *pages,
                           xhci_device_dma_t *device);
/* Prepare A1-only Input Context after the first 8 descriptor bytes. */
int xhci_device_prepare_ep0_evaluate(const xhci_caps_t *caps,
                                     xhci_device_dma_t *device,
                                     uint16_t max_packet);
/* Prepare two BOT endpoint rings and an Input Context for Configure Endpoint. */
int xhci_device_prepare_bot(const xhci_caps_t *caps,
                            const xhci_dma_pages_t *pages,
                            xhci_device_dma_t *device, uint8_t port,
                            const usb_bot_interface_t *bot);
/* Configure a USB2 Hub Slot and its status-change interrupt IN endpoint. */
int xhci_device_prepare_usb2_hub(const xhci_caps_t *caps,
                                  const xhci_dma_pages_t *pages,
                                  xhci_device_dma_t *device, uint8_t root_port,
                                  const usb_hub_interface_t *interface,
                                  const usb_hub_descriptor_t *hub);
/* Submit one IN control TD on EP0; caller rings doorbell and waits for status. */
int xhci_ep0_prepare_control_in_type(xhci_device_dma_t *device,
                                     uint8_t request_type, uint8_t request,
                                     uint16_t value, uint16_t index,
                                     uint16_t length,
                                     xhci_ep0_transfer_t *transfer);
/* Standard device-to-host request (bmRequestType 0x80). */
int xhci_ep0_prepare_control_in(xhci_device_dma_t *device,
                                uint8_t request, uint16_t value,
                                uint16_t index, uint16_t length,
                                xhci_ep0_transfer_t *transfer);
/* Host-to-device request with no data stage; class port requests use 0x23. */
int xhci_ep0_prepare_no_data_type(xhci_device_dma_t *device,
                                  uint8_t request_type, uint8_t request,
                                  uint16_t value, uint16_t index,
                                  xhci_ep0_transfer_t *transfer);
/* Standard request wrapper (for SET_CONFIGURATION). */
int xhci_ep0_prepare_no_data(xhci_device_dma_t *device,
                             uint8_t request, uint16_t value,
                             uint16_t index,
                             xhci_ep0_transfer_t *transfer);
/* 0 = expected event, -1 = error. A short data event precedes status. */
int xhci_ep0_control_event(xhci_device_dma_t *device, uint8_t slot,
                           const xhci_trb_t *event,
                           xhci_ep0_transfer_t *transfer);
/* One Normal TRB and one shared 4 KiB data page; only one bulk TD pending. */
int xhci_bulk_prepare(xhci_device_dma_t *device, int in, uint16_t length,
                      xhci_bulk_transfer_t *transfer);
int xhci_bulk_event(xhci_device_dma_t *device, uint8_t slot,
                    const xhci_trb_t *event,
                    xhci_bulk_transfer_t *transfer);
/* One Hub status bitmap TD; the receive page is separate from EP0 data. */
int xhci_hub_interrupt_prepare(xhci_device_dma_t *device, uint16_t length,
                                xhci_hub_interrupt_transfer_t *transfer);
int xhci_hub_interrupt_event(xhci_device_dma_t *device, uint8_t slot,
                              const xhci_trb_t *event,
                              xhci_hub_interrupt_transfer_t *transfer);

#endif
