#include "machine/usb/xhci_ring.h"
#include "lib/io.h"
#include "lib/string.h"

_Static_assert(sizeof(xhci_trb_t) == 16, "xHCI TRB must be 16 bytes");
_Static_assert(sizeof(xhci_erst_entry_t) == 16,
               "xHCI ERST entry must be 16 bytes");

int xhci_command_ring_init(xhci_command_ring_t *ring, xhci_trb_t *page,
                           uint64_t physical, int dma_64bit)
{
    if (!ring || !page || ((uintptr_t)page & 0xfff) ||
        !physical || (physical & 0xfff) ||
        (!dma_64bit && physical > UINT32_MAX - 4095u))
        return -1;

    memset(page, 0, 4096);
    page[XHCI_COMMAND_TRBS].parameter = physical;
    page[XHCI_COMMAND_TRBS].control =
        (XHCI_TRB_TYPE_LINK << 10) | XHCI_TRB_TOGGLE_CYCLE | XHCI_TRB_CYCLE;
    clflush_range(page, 4096);
    *ring = (xhci_command_ring_t){
        .trbs = page, .physical = physical, .cycle = 1,
    };
    return 0;
}

int xhci_command_ring_enqueue(xhci_command_ring_t *ring,
                              const xhci_trb_t *command, uint64_t *physical)
{
    if (!ring || !ring->trbs || !command || !physical ||
        ring->outstanding >= XHCI_COMMAND_CAPACITY)
        return -1;
    unsigned type = (command->control >> 10) & 0x3fu;
    if (type < 9 || type > 23) return -1; /* command TRB types */

    uint16_t index = ring->enqueue;
    if (index == XHCI_COMMAND_TRBS - 1) {
        /* Publish the Link for this pass before making the last command
         * visible; the controller may reach it immediately. */
        xhci_trb_t *link = &ring->trbs[XHCI_COMMAND_TRBS];
        __atomic_store_n(&link->control,
                         (link->control & ~XHCI_TRB_CYCLE) | ring->cycle,
                         __ATOMIC_RELEASE);
        clflush_range(link, sizeof(*link));
    }

    xhci_trb_t *slot = &ring->trbs[index];
    slot->parameter = command->parameter;
    slot->status = command->status;
    __atomic_store_n(&slot->control,
                     (command->control & ~XHCI_TRB_CYCLE) | ring->cycle,
                     __ATOMIC_RELEASE);
    clflush_range(slot, sizeof(*slot));
    *physical = ring->physical + index * sizeof(*slot);
    ring->outstanding++;
    ring->enqueue = index + 1;
    if (ring->enqueue == XHCI_COMMAND_TRBS) {
        ring->enqueue = 0;
        ring->cycle ^= 1;
    }
    return 0;
}

int xhci_command_ring_retire(xhci_command_ring_t *ring, uint64_t physical)
{
    if (!ring || !ring->trbs || !ring->outstanding ||
        physical != ring->physical +
                    ring->dequeue * sizeof(xhci_trb_t))
        return -1;
    ring->outstanding--;
    if (++ring->dequeue == XHCI_COMMAND_TRBS)
        ring->dequeue = 0;
    return 0;
}

int xhci_event_ring_init(xhci_event_ring_t *ring, xhci_trb_t *page,
                         uint64_t physical, xhci_erst_entry_t *erst,
                         uint64_t erst_physical, int dma_64bit)
{
    if (!ring || !page || !erst || ((uintptr_t)page & 0xfff) ||
        ((uintptr_t)erst & 63) || !physical || (physical & 0xfff) ||
        !erst_physical || (erst_physical & 63) ||
        (!dma_64bit && (physical > UINT32_MAX - 4095u ||
                        erst_physical > UINT32_MAX - 63u)))
        return -1;
    memset(page, 0, 4096);
    memset(erst, 0, 64);
    erst[0].segment_base = physical;
    erst[0].segment_size = XHCI_EVENT_TRBS;
    clflush_range(page, 4096);
    clflush_range(erst, 64);
    *ring = (xhci_event_ring_t){
        .trbs = page, .physical = physical, .cycle = 1,
    };
    return 0;
}

int xhci_event_ring_poll(xhci_event_ring_t *ring, xhci_trb_t *event)
{
    if (!ring || !ring->trbs || !event) return -1;
    xhci_trb_t *slot = &ring->trbs[ring->dequeue];
    clflush_range(slot, sizeof(*slot));
    uint32_t control = __atomic_load_n(&slot->control, __ATOMIC_ACQUIRE);
    if ((control & XHCI_TRB_CYCLE) != ring->cycle) return 0;
    *event = *slot;
    if (++ring->dequeue == XHCI_EVENT_TRBS) {
        ring->dequeue = 0;
        ring->cycle ^= 1;
    }
    return 1;
}

uint64_t xhci_event_ring_dequeue_phys(const xhci_event_ring_t *ring)
{
    if (!ring || !ring->trbs) return 0;
    return ring->physical + ring->dequeue * sizeof(xhci_trb_t);
}
