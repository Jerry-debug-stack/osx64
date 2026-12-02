#include "machine/usb/xhci_device.h"
#include "lib/io.h"
#include "lib/string.h"

static void xhci_device_release_safe(const xhci_dma_pages_t *pages,
                                      xhci_device_dma_t *device)
{
    if (!pages || !pages->free || !device) return;
    if (device->bulk_in)
        pages->free(1, device->bulk_in_physical, pages->context);
    if (device->bulk_out)
        pages->free(1, device->bulk_out_physical, pages->context);
    if (device->interrupt_in)
        pages->free(1, device->interrupt_in_physical, pages->context);
    if (device->interrupt_data)
        pages->free(1, device->interrupt_data_physical, pages->context);
    if (device->data)
        pages->free(XHCI_BULK_DATA_ALLOC_PAGES,
                    device->data_allocation_physical, pages->context);
    if (device->ep0) pages->free(1, device->ep0_physical, pages->context);
    if (device->input) pages->free(1, device->input_physical, pages->context);
    if (device->output) pages->free(1, device->output_physical, pages->context);
    *device = (xhci_device_dma_t){0};
}

static void xhci_fill_slot_topology(const xhci_device_dma_t *device,
                                     uint32_t *slot, uint8_t last_dci)
{
    slot[0] = ((uint32_t)last_dci << 27) |
              ((uint32_t)device->speed_id << 20) |
              device->route_string;
    slot[1] = (uint32_t)device->root_port << 16;
    slot[2] = (uint32_t)device->tt_hub_slot |
              ((uint32_t)device->tt_port << 8);
}

void xhci_device_release_halted(const xhci_dma_pages_t *pages,
                                xhci_device_dma_t *device)
{
    xhci_device_release_safe(pages, device);
}

void xhci_device_release_disabled(const xhci_dma_pages_t *pages,
                                  xhci_device_dma_t *device)
{
    xhci_device_release_safe(pages, device);
}

int xhci_device_alloc_root(const xhci_caps_t *caps,
                           const xhci_dma_pages_t *pages,
                           uint8_t port, uint8_t slot, uint8_t speed_id,
                           xhci_device_dma_t *device)
{
    if (!caps || !pages || !device || device->output || device->input ||
        device->ep0 || !port || port > caps->max_ports ||
        !slot || slot > caps->max_slots ||
        (caps->context_bytes != 32 && caps->context_bytes != 64) ||
        speed_id < 1 || speed_id > 4)
        return -1;
    *device = (xhci_device_dma_t){0};
    device->speed_id = speed_id;
    device->root_port = port;
    void *mapped;
    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->output_physical, &mapped) != 0)
        return -1;
    device->output = mapped;
    memset(device->output, 0, 4096);
    clflush_range(device->output, 4096);

    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->input_physical, &mapped) != 0)
        goto fail;
    device->input = mapped;
    memset(device->input, 0, 4096);

    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->ep0_physical, &mapped) != 0)
        goto fail;
    device->ep0 = mapped;
    memset(device->ep0, 0, 4096);
    device->ep0[255].parameter = device->ep0_physical;
    device->ep0[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                               XHCI_TRB_TOGGLE_CYCLE | XHCI_TRB_CYCLE;
    clflush_range(device->ep0, 4096);
    device->ep0_cycle = 1;

    /* Input Control Context: A0 (Slot) and A1 (default control endpoint). */
    device->input[1] = 3;
    uint32_t *slot_context = device->input + caps->context_bytes / 4;
    xhci_fill_slot_topology(device, slot_context, 1);
    uint32_t *ep0_context = slot_context + caps->context_bytes / 4;
    unsigned ep0_packet = speed_id == 4 ? 512u : speed_id == 3 ? 64u : 8u;
    ep0_context[1] = (ep0_packet << 16) |
                     (4u << 3) | (3u << 1);
    uint64_t dequeue = device->ep0_physical | 1u; /* DCS=1 */
    ep0_context[2] = (uint32_t)dequeue;
    ep0_context[3] = (uint32_t)(dequeue >> 32);
    ep0_context[4] = 8; /* Average TRB Length for control endpoints */
    clflush_range(device->input, 4096);
    return 0;

fail:
    xhci_device_release_halted(pages, device);
    return -1;
}

int xhci_device_alloc_usb3_root(const xhci_caps_t *caps,
                                const xhci_dma_pages_t *pages,
                                uint8_t port, uint8_t slot,
                                xhci_device_dma_t *device)
{
    return xhci_device_alloc_root(caps, pages, port, slot, 4, device);
}

int xhci_device_route_usb2_child(const xhci_caps_t *caps,
                                 xhci_device_dma_t *device,
                                 uint8_t parent_hub_slot,
                                 uint8_t parent_hub_speed,
                                 uint8_t downstream_port)
{
    if (!caps || !device || !device->input || !device->output ||
        !device->ep0 || device->data || device->ep0_pending ||
        !device->root_port || device->root_port > caps->max_ports ||
        device->route_string || !parent_hub_slot ||
        parent_hub_slot > caps->max_slots ||
        !downstream_port || downstream_port > 15 ||
        (caps->context_bytes != 32 && caps->context_bytes != 64) ||
        (parent_hub_speed != 1 && parent_hub_speed != 3) ||
        (device->speed_id != 1 && device->speed_id != 2 &&
         device->speed_id != 3) ||
        (parent_hub_speed == 1 && device->speed_id == 3))
        return -1;
    device->route_string = downstream_port;
    if (parent_hub_speed == 3 && device->speed_id <= 2) {
        device->tt_hub_slot = parent_hub_slot;
        device->tt_port = downstream_port;
    }
    uint32_t *slot = device->input + caps->context_bytes / sizeof(uint32_t);
    xhci_fill_slot_topology(device, slot, 1);
    clflush_range(device->input, 4096);
    return 0;
}

int xhci_device_alloc_data(const xhci_caps_t *caps,
                           const xhci_dma_pages_t *pages,
                           xhci_device_dma_t *device)
{
    if (!caps || !pages || !device || !device->ep0 || device->data)
        return -1;
    void *mapped;
    uint64_t allocation;
    if (xhci_dma_take(pages, XHCI_BULK_DATA_ALLOC_PAGES, caps->dma_64bit,
                      &allocation, &mapped) != 0)
        return -1;
    /* One Normal TRB must stay inside a 64 KiB physical window. The extra
     * pages let the data buffer skip to the next window when necessary. */
    uint32_t remaining = 0x10000u - (allocation & 0xffffu);
    uint32_t offset = remaining < XHCI_BULK_DATA_BYTES ? remaining : 0;
    if (offset + XHCI_BULK_DATA_BYTES >
        XHCI_BULK_DATA_ALLOC_PAGES * 4096u) {
        pages->free(XHCI_BULK_DATA_ALLOC_PAGES, allocation, pages->context);
        return -1;
    }
    device->data_allocation_physical = allocation;
    device->data_physical = allocation + offset;
    device->data = (uint8_t *)mapped + offset;
    memset(device->data, 0, XHCI_BULK_DATA_BYTES);
    clflush_range(device->data, XHCI_BULK_DATA_BYTES);
    return 0;
}

int xhci_device_prepare_ep0_evaluate(const xhci_caps_t *caps,
                                     xhci_device_dma_t *device,
                                     uint16_t max_packet)
{
    if (!caps || !device || !device->input || !device->output ||
        !device->input_physical || !device->ep0 || !device->ep0_physical ||
        device->speed_id != 1 || device->ep0_pending ||
        (caps->context_bytes != 32 && caps->context_bytes != 64) ||
        (max_packet != 16 && max_packet != 32 && max_packet != 64))
        return -1;
    memset(device->input, 0, 4096);
    device->input[1] = 1u << 1; /* A1 only; no Drop Context flags. */
    uint32_t *ep0 = device->input + 2 * caps->context_bytes / 4;
    ep0[1] = ((uint32_t)max_packet << 16) | (4u << 3) | (3u << 1);
    ep0[2] = (uint32_t)(device->ep0_physical | 1u);
    ep0[3] = (uint32_t)((device->ep0_physical | 1u) >> 32);
    ep0[4] = 8;
    clflush_range(device->input, 4096);
    return 0;
}

static void xhci_device_release_bulk(const xhci_dma_pages_t *pages,
                                      xhci_device_dma_t *device)
{
    if (device->bulk_in)
        pages->free(1, device->bulk_in_physical, pages->context);
    if (device->bulk_out)
        pages->free(1, device->bulk_out_physical, pages->context);
    device->bulk_in = device->bulk_out = NULL;
    device->bulk_in_physical = device->bulk_out_physical = 0;
    device->bulk_in_dci = device->bulk_out_dci = 0;
    device->bulk_enqueue[0] = device->bulk_enqueue[1] = 0;
    device->bulk_cycle[0] = device->bulk_cycle[1] = 0;
    device->bulk_pending = 0;
    device->bulk_pending_dci = 0;
    device->bulk_stalled_dci = 0;
    device->bot_data_actual = 0;
}

static void xhci_device_release_interrupt(const xhci_dma_pages_t *pages,
                                           xhci_device_dma_t *device)
{
    if (device->interrupt_data)
        pages->free(1, device->interrupt_data_physical, pages->context);
    if (device->interrupt_in)
        pages->free(1, device->interrupt_in_physical, pages->context);
    device->interrupt_data = NULL;
    device->interrupt_in = NULL;
    device->interrupt_data_physical = 0;
    device->interrupt_in_physical = 0;
    device->interrupt_in_dci = 0;
    device->interrupt_pending = 0;
    device->interrupt_enqueue = 0;
    device->interrupt_cycle = 0;
}

static void xhci_init_transfer_page(xhci_trb_t *trbs, uint64_t physical)
{
    memset(trbs, 0, 4096);
    trbs[255].parameter = physical;
    trbs[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                        XHCI_TRB_TOGGLE_CYCLE | XHCI_TRB_CYCLE;
    clflush_range(trbs, 4096);
}

static void xhci_fill_bulk_context(xhci_device_dma_t *device,
                                    uint8_t context_bytes, uint8_t dci,
                                    uint16_t packet, uint64_t ring,
                                    int in)
{
    uint32_t *ep = device->input +
                   ((unsigned)dci + 1) * context_bytes / sizeof(uint32_t);
    ep[1] = ((uint32_t)packet << 16) |
            ((in ? 6u : 2u) << 3) | (3u << 1);
    ep[2] = (uint32_t)(ring | 1u);
    ep[3] = (uint32_t)((ring | 1u) >> 32);
    ep[4] = 3072; /* xHCI §4.14.1 recommends 3 KiB initially for bulk. */
}

int xhci_device_prepare_bot(const xhci_caps_t *caps,
                            const xhci_dma_pages_t *pages,
                            xhci_device_dma_t *device, uint8_t port,
                            const usb_bot_interface_t *bot)
{
    if (!caps || !pages || !device || !device->input ||
        !device->output || !device->ep0 || !bot ||
        !port || port != device->root_port ||
        port > caps->max_ports || !bot->configuration ||
        device->bulk_in || device->bulk_out ||
        (caps->context_bytes != 32 && caps->context_bytes != 64) ||
        !(bot->bulk_in & 0x80) || (bot->bulk_out & 0x80) ||
        !(bot->bulk_in & 0x0f) || !(bot->bulk_out & 0x0f) ||
        (bot->bulk_in & 0x70) || (bot->bulk_out & 0x70) ||
        (device->speed_id != 1 && device->speed_id != 3 &&
         device->speed_id != 4) ||
        !bot->bulk_in_packet ||
        bot->bulk_in_packet > (device->speed_id == 1 ? 64 :
                               device->speed_id == 3 ? 512 : 1024) ||
        !bot->bulk_out_packet ||
        bot->bulk_out_packet > (device->speed_id == 1 ? 64 :
                                device->speed_id == 3 ? 512 : 1024))
        return -1;
    uint8_t in_dci = (bot->bulk_in & 0x0f) * 2 + 1;
    uint8_t out_dci = (bot->bulk_out & 0x0f) * 2;
    void *mapped;
    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->bulk_out_physical, &mapped) != 0)
        return -1;
    device->bulk_out = mapped;
    xhci_init_transfer_page(device->bulk_out,
                             device->bulk_out_physical);
    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->bulk_in_physical, &mapped) != 0) {
        xhci_device_release_bulk(pages, device);
        return -1;
    }
    device->bulk_in = mapped;
    xhci_init_transfer_page(device->bulk_in,
                             device->bulk_in_physical);
    device->bulk_in_dci = in_dci;
    device->bulk_out_dci = out_dci;
    device->bulk_cycle[0] = device->bulk_cycle[1] = 1;

    /* Input Control Context: A0 and exactly the two new Endpoint Contexts. */
    memset(device->input, 0, 4096);
    device->input[1] = 1u | (1u << in_dci) | (1u << out_dci);
    uint32_t *slot = device->input + caps->context_bytes / 4;
    uint8_t last_dci = in_dci > out_dci ? in_dci : out_dci;
    xhci_fill_slot_topology(device, slot, last_dci);
    xhci_fill_bulk_context(device, caps->context_bytes, in_dci,
                            bot->bulk_in_packet, device->bulk_in_physical, 1);
    xhci_fill_bulk_context(device, caps->context_bytes, out_dci,
                            bot->bulk_out_packet, device->bulk_out_physical, 0);
    clflush_range(device->input, 4096);
    return 0;
}

int xhci_device_prepare_usb2_hub(const xhci_caps_t *caps,
                                  const xhci_dma_pages_t *pages,
                                  xhci_device_dma_t *device, uint8_t root_port,
                                  const usb_hub_interface_t *interface,
                                  const usb_hub_descriptor_t *hub)
{
    if (!caps || !pages || !device || !device->input || !device->output ||
        !device->ep0 || !interface || !hub || !root_port ||
        root_port != device->root_port ||
        root_port > caps->max_ports || !interface->configuration ||
        !hub->ports || hub->ports > USB_HUB_MAX_PORTS ||
        device->interrupt_in || device->bulk_in || device->bulk_out ||
        (caps->context_bytes != 32 && caps->context_bytes != 64) ||
        (device->speed_id != 1 && device->speed_id != 3) ||
        (interface->interrupt_in & 0xf0) != 0x80 ||
        !(interface->interrupt_in & 0x0f) || !interface->interval ||
        (device->speed_id == 3 && interface->interval > 16) ||
        interface->interrupt_packet < (hub->ports + 1 + 7) / 8 ||
        interface->interrupt_packet >
            (device->speed_id == 1 ? 64 : 1024))
        return -1;
    uint8_t dci = (interface->interrupt_in & 0x0f) * 2 + 1;
    uint8_t interval = device->speed_id == 3 ?
                       interface->interval - 1 : 3;
    if (device->speed_id == 1)
        for (uint8_t frames = interface->interval; frames > 1; frames >>= 1)
            interval++;
    void *mapped;
    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->interrupt_in_physical, &mapped) != 0)
        return -1;
    device->interrupt_in = mapped;
    xhci_init_transfer_page(device->interrupt_in,
                             device->interrupt_in_physical);
    if (xhci_dma_take(pages, 1, caps->dma_64bit,
                      &device->interrupt_data_physical, &mapped) != 0) {
        xhci_device_release_interrupt(pages, device);
        return -1;
    }
    device->interrupt_data = mapped;
    memset(device->interrupt_data, 0, 4096);
    clflush_range(device->interrupt_data, 4096);
    device->interrupt_in_dci = dci;
    device->interrupt_cycle = 1;

    memset(device->input, 0, 4096);
    device->input[1] = 1u | (1u << dci); /* Slot and interrupt IN. */
    uint32_t *slot = device->input + caps->context_bytes / sizeof(uint32_t);
    xhci_fill_slot_topology(device, slot, dci);
    slot[0] |= 1u << 26;
    slot[1] |= (uint32_t)hub->ports << 24;
    if (device->speed_id == 3)
        slot[2] |= ((uint32_t)(hub->characteristics >> 5) & 3u) << 16;
    uint32_t *ep = device->input +
                   ((unsigned)dci + 1) * caps->context_bytes /
                   sizeof(uint32_t);
    ep[0] = (uint32_t)interval << 16;
    ep[1] = ((uint32_t)interface->interrupt_packet << 16) |
            (7u << 3) | (3u << 1); /* Interrupt IN, three retries. */
    uint64_t dequeue = device->interrupt_in_physical | 1u;
    ep[2] = (uint32_t)dequeue;
    ep[3] = (uint32_t)(dequeue >> 32);
    ep[4] = ((uint32_t)interface->interrupt_packet << 16) |
            interface->interrupt_packet; /* Max ESIT, average TRB length. */
    clflush_range(device->input, 4096);
    return 0;
}

static int xhci_ep0_valid(const xhci_device_dma_t *device,
                          const xhci_ep0_transfer_t *transfer,
                          unsigned trbs)
{
    return device && device->ep0 && device->ep0_physical && transfer &&
           !device->ep0_pending && device->ep0_enqueue < 255 &&
           device->ep0_cycle <= 1 && (trbs == 2 || trbs == 3);
}

/* No TD spans Link. Publish the new TD before padding the old segment with
 * event-free No Op TRBs, then let the controller traverse Link. */
static void xhci_ep0_position(xhci_device_dma_t *device, unsigned trbs,
                               uint16_t *at, uint8_t *cycle)
{
    *at = device->ep0_enqueue;
    *cycle = device->ep0_cycle;
    if (*at + trbs > 255) {
        *at = 0;
        *cycle ^= 1;
    }
}

static void xhci_ep0_advance(xhci_device_dma_t *device,
                              uint16_t at, uint8_t cycle, unsigned trbs)
{
    uint16_t old_at = device->ep0_enqueue;
    uint8_t old_cycle = device->ep0_cycle;
    if (at == 0 && old_at != 0) {
        device->ep0[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                                   XHCI_TRB_TOGGLE_CYCLE | old_cycle;
        clflush_range(&device->ep0[255], sizeof(xhci_trb_t));
        for (unsigned i = 255; i-- > old_at;) {
            device->ep0[i] = (xhci_trb_t){
                .control = (XHCI_TRB_TYPE_NOOP_TRANSFER << 10) | old_cycle,
            };
            clflush_range(&device->ep0[i], sizeof(xhci_trb_t));
        }
    }
    device->ep0_pending = 1;
    device->ep0_enqueue = at + trbs;
    device->ep0_cycle = cycle;
    if (device->ep0_enqueue == 255) {
        device->ep0_enqueue = 0;
        device->ep0_cycle ^= 1;
    }
}

int xhci_ep0_prepare_control_in_type(xhci_device_dma_t *device,
                                     uint8_t request_type, uint8_t request,
                                     uint16_t value, uint16_t index,
                                     uint16_t length,
                                     xhci_ep0_transfer_t *transfer)
{
    if (!xhci_ep0_valid(device, transfer, 3) || !device->data ||
        !device->data_physical || !length || length > 4096 ||
        !(request_type & 0x80) || (request_type & 0x60) == 0x60)
        return -1;
    uint16_t at;
    uint8_t cycle;
    xhci_ep0_position(device, 3, &at, &cycle);
    /* Device-to-host control request, with OUT status. */
    const xhci_trb_t setup = {
        .parameter = (uint64_t)request_type | ((uint64_t)request << 8) |
                     ((uint64_t)value << 16) |
                     ((uint64_t)index << 32) |
                     ((uint64_t)length << 48),
        .status = 8,
        .control = (XHCI_TRB_TYPE_SETUP_STAGE << 10) |
                   (3u << 16) | (1u << 6) | cycle,
    };
    const xhci_trb_t data = {
        .parameter = device->data_physical,
        .status = length,
        .control = (XHCI_TRB_TYPE_DATA_STAGE << 10) |
                   (1u << 16) | (1u << 2) | cycle,
    };
    const xhci_trb_t status = {
        .control = (XHCI_TRB_TYPE_STATUS_STAGE << 10) |
                   (1u << 5) | cycle,
    };
    if (at + 3 == 255) {
        device->ep0[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                                   XHCI_TRB_TOGGLE_CYCLE | cycle;
        clflush_range(&device->ep0[255], sizeof(xhci_trb_t));
    }
    memset(device->data, 0, length);
    clflush_range(device->data, length);
    *transfer = (xhci_ep0_transfer_t){
        .data_trb = device->ep0_physical + (uint64_t)(at + 1) * 16,
        .status_trb = device->ep0_physical + (uint64_t)(at + 2) * 16,
        .requested = length, .actual = length,
    };
    /* Publish Setup last, after the remaining TD and the receive page. */
    device->ep0[at + 2] = status;
    device->ep0[at + 1] = data;
    clflush_range(&device->ep0[at + 1], 2 * sizeof(xhci_trb_t));
    device->ep0[at] = setup;
    clflush_range(&device->ep0[at], sizeof(xhci_trb_t));
    xhci_ep0_advance(device, at, cycle, 3);
    return 0;
}

int xhci_ep0_prepare_control_in(xhci_device_dma_t *device,
                                uint8_t request, uint16_t value,
                                uint16_t index, uint16_t length,
                                xhci_ep0_transfer_t *transfer)
{
    return xhci_ep0_prepare_control_in_type(device, 0x80, request, value,
                                            index, length, transfer);
}

int xhci_ep0_prepare_no_data_type(xhci_device_dma_t *device,
                                  uint8_t request_type, uint8_t request,
                                  uint16_t value, uint16_t index,
                                  xhci_ep0_transfer_t *transfer)
{
    if (!xhci_ep0_valid(device, transfer, 2) ||
        (request_type & 0x80) || (request_type & 0x60) == 0x60)
        return -1;
    uint16_t at;
    uint8_t cycle;
    xhci_ep0_position(device, 2, &at, &cycle);
    if (at + 2 == 255) {
        device->ep0[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                                   XHCI_TRB_TOGGLE_CYCLE | cycle;
        clflush_range(&device->ep0[255], sizeof(xhci_trb_t));
    }
    *transfer = (xhci_ep0_transfer_t){
        .status_trb = device->ep0_physical + (uint64_t)(at + 1) * 16,
    };
    device->ep0[at + 1] = (xhci_trb_t){
        .control = (XHCI_TRB_TYPE_STATUS_STAGE << 10) |
                   (1u << 16) | (1u << 5) | cycle,
    };
    clflush_range(&device->ep0[at + 1], sizeof(xhci_trb_t));
    device->ep0[at] = (xhci_trb_t){
        .parameter = (uint64_t)request_type | ((uint64_t)request << 8) |
                     ((uint64_t)value << 16) |
                     ((uint64_t)index << 32),
        .status = 8,
        .control = (XHCI_TRB_TYPE_SETUP_STAGE << 10) |
                   (1u << 6) | cycle,
    };
    clflush_range(&device->ep0[at], sizeof(xhci_trb_t));
    xhci_ep0_advance(device, at, cycle, 2);
    return 0;
}

int xhci_ep0_prepare_no_data(xhci_device_dma_t *device,
                             uint8_t request, uint16_t value,
                             uint16_t index,
                             xhci_ep0_transfer_t *transfer)
{
    return xhci_ep0_prepare_no_data_type(device, 0, request, value, index,
                                         transfer);
}

int xhci_ep0_control_event(xhci_device_dma_t *device, uint8_t slot,
                           const xhci_trb_t *event,
                           xhci_ep0_transfer_t *transfer)
{
    if (!device || !device->ep0 || !device->ep0_pending ||
        !slot || !event || !transfer || transfer->complete ||
        transfer->requested > 4096 ||
        transfer->actual > transfer->requested ||
        ((event->control >> 10) & 0x3fu) != XHCI_TRB_TYPE_TRANSFER_EVENT ||
        (event->control & (1u << 2)) ||
        (event->control >> 24) != slot ||
        ((event->control >> 16) & 0x1fu) != 1)
        return -1;
    unsigned code = event->status >> 24;
    if (transfer->data_trb && event->parameter == transfer->data_trb) {
        unsigned residual = event->status & 0xffffffu;
        if (code != XHCI_COMPLETION_SHORT_PACKET ||
            residual > transfer->requested || transfer->short_seen)
            return -1;
        transfer->actual = transfer->requested - residual;
        transfer->short_seen = 1;
        return 0;
    }
    if (event->parameter != transfer->status_trb ||
        code != XHCI_COMPLETION_SUCCESS || (event->status & 0xffffffu))
        return -1;
    transfer->complete = 1;
    device->ep0_pending = 0;
    return 0;
}

int xhci_bulk_prepare(xhci_device_dma_t *device, int in, uint16_t length,
                      xhci_bulk_transfer_t *transfer)
{
    if (!device || !transfer || !device->data ||
        !device->data_physical || (device->data_physical & 4095u) ||
        !length || length > XHCI_BULK_DATA_BYTES ||
        (device->data_physical & 0xffffu) + length > 0x10000u ||
        device->bulk_pending ||
        device->bulk_stalled_dci)
        return -1;
    unsigned direction = !!in;
    xhci_trb_t *ring = direction ? device->bulk_in : device->bulk_out;
    uint64_t ring_physical = direction ? device->bulk_in_physical :
                                         device->bulk_out_physical;
    uint8_t dci = direction ? device->bulk_in_dci : device->bulk_out_dci;
    unsigned at = device->bulk_enqueue[direction];
    unsigned cycle = device->bulk_cycle[direction];
    if (!ring || !ring_physical || !dci || at >= 255 || cycle > 1)
        return -1;

    if (direction) memset(device->data, 0, length);
    clflush_range(device->data, length);
    if (at == 254) {
        ring[255].control = (XHCI_TRB_TYPE_LINK << 10) |
                            XHCI_TRB_TOGGLE_CYCLE | cycle;
        clflush_range(&ring[255], sizeof(xhci_trb_t));
    }
    ring[at] = (xhci_trb_t){
        .parameter = device->data_physical,
        .status = length,
        .control = (XHCI_TRB_TYPE_NORMAL << 10) |
                   (direction ? (1u << 2) : 0) | (1u << 5) | cycle,
    };
    clflush_range(&ring[at], sizeof(xhci_trb_t));
    *transfer = (xhci_bulk_transfer_t){
        .trb_physical = ring_physical + (uint64_t)at * 16,
        .requested = length, .actual = length, .in = direction,
    };
    device->bulk_pending = 1;
    device->bulk_pending_dci = dci;
    device->bulk_enqueue[direction] = at == 254 ? 0 : at + 1;
    if (at == 254) device->bulk_cycle[direction] ^= 1;
    return 0;
}

int xhci_bulk_event(xhci_device_dma_t *device, uint8_t slot,
                    const xhci_trb_t *event,
                    xhci_bulk_transfer_t *transfer)
{
    if (!device || !device->bulk_pending || !slot || !event ||
        !transfer || transfer->complete || transfer->in > 1 ||
        !transfer->trb_physical || !transfer->requested ||
        ((event->control >> 10) & 0x3fu) != XHCI_TRB_TYPE_TRANSFER_EVENT ||
        (event->control & (1u << 2)) ||
        (event->control >> 24) != slot ||
        ((event->control >> 16) & 0x1fu) !=
            (transfer->in ? device->bulk_in_dci : device->bulk_out_dci) ||
        event->parameter != transfer->trb_physical)
        return -1;
    unsigned remaining = event->status & 0xffffffu;
    unsigned code = event->status >> 24;
    if (code == XHCI_COMPLETION_STALL_ERROR &&
        remaining <= transfer->requested && !device->bulk_stalled_dci) {
        /* The event length is the residue of this single-TRB TD. */
        transfer->actual = transfer->requested - remaining;
        device->bulk_stalled_dci = device->bulk_pending_dci;
        return XHCI_BULK_STALL;
    }
    if (remaining > transfer->requested ||
        !((code == XHCI_COMPLETION_SUCCESS && remaining == 0) ||
          (code == XHCI_COMPLETION_SHORT_PACKET && transfer->in)))
        return -1;
    transfer->actual = transfer->requested - remaining;
    transfer->complete = 1;
    device->bulk_pending = 0;
    device->bulk_pending_dci = 0;
    return 0;
}

int xhci_hub_interrupt_prepare(xhci_device_dma_t *device, uint16_t length,
                                xhci_hub_interrupt_transfer_t *transfer)
{
    if (!device || !transfer || !device->interrupt_in ||
        !device->interrupt_in_physical || !device->interrupt_data ||
        !device->interrupt_data_physical ||
        (device->interrupt_data_physical & 4095u) ||
        !device->interrupt_in_dci || !length ||
        length > USB_HUB_BITMAP_BYTES || device->interrupt_pending ||
        device->interrupt_enqueue >= 255 || device->interrupt_cycle > 1)
        return -1;
    unsigned at = device->interrupt_enqueue;
    unsigned cycle = device->interrupt_cycle;
    memset(device->interrupt_data, 0, length);
    clflush_range(device->interrupt_data, length);
    if (at == 254) {
        device->interrupt_in[255].control =
            (XHCI_TRB_TYPE_LINK << 10) | XHCI_TRB_TOGGLE_CYCLE | cycle;
        clflush_range(&device->interrupt_in[255], sizeof(xhci_trb_t));
    }
    device->interrupt_in[at] = (xhci_trb_t){
        .parameter = device->interrupt_data_physical,
        .status = length,
        .control = (XHCI_TRB_TYPE_NORMAL << 10) | (1u << 5) | cycle,
    };
    clflush_range(&device->interrupt_in[at], sizeof(xhci_trb_t));
    *transfer = (xhci_hub_interrupt_transfer_t){
        .trb_physical = device->interrupt_in_physical + (uint64_t)at * 16,
        .requested = length,
    };
    device->interrupt_pending = 1;
    device->interrupt_enqueue = at == 254 ? 0 : at + 1;
    if (at == 254) device->interrupt_cycle ^= 1;
    return 0;
}

int xhci_hub_interrupt_event(xhci_device_dma_t *device, uint8_t slot,
                              const xhci_trb_t *event,
                              xhci_hub_interrupt_transfer_t *transfer)
{
    if (!device || !device->interrupt_pending || !slot || !event ||
        !transfer || transfer->complete || !transfer->trb_physical ||
        !transfer->requested || transfer->requested > USB_HUB_BITMAP_BYTES ||
        ((event->control >> 10) & 0x3fu) != XHCI_TRB_TYPE_TRANSFER_EVENT ||
        (event->control & (1u << 2)) || (event->control >> 24) != slot ||
        ((event->control >> 16) & 0x1fu) != device->interrupt_in_dci ||
        event->parameter != transfer->trb_physical)
        return -1;
    unsigned remaining = event->status & 0xffffffu;
    unsigned code = event->status >> 24;
    if (remaining > transfer->requested ||
        !((code == XHCI_COMPLETION_SUCCESS && remaining == 0) ||
          (code == XHCI_COMPLETION_SHORT_PACKET &&
           remaining < transfer->requested)))
        return -1;
    transfer->actual = transfer->requested - remaining;
    transfer->complete = 1;
    device->interrupt_pending = 0;
    clflush_range(device->interrupt_data, transfer->requested);
    return 0;
}
