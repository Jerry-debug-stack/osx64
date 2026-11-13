#include "machine/usb/xhci_dma.h"
#include "lib/io.h"
#include "lib/string.h"

static int xhci_dma_address_valid(uint64_t physical, uint32_t pages,
                                  int dma_64bit)
{
    if (!physical || (physical & 0xfff) || !pages ||
        physical > UINT64_MAX - ((uint64_t)pages << 12) + 1)
        return 0;
    return dma_64bit ||
           physical + ((uint64_t)pages << 12) - 1 <= UINT32_MAX;
}

int xhci_dma_take(const xhci_dma_pages_t *ops, uint32_t count,
                  int dma_64bit, uint64_t *physical, void **virtual)
{
    if (!ops || !ops->alloc || !ops->free || !ops->map ||
        !count || !physical || !virtual)
        return -1;
    uint64_t address = ops->alloc(count, ops->context);
    if (!address) return -1;
    if (!xhci_dma_address_valid(address, count, dma_64bit)) {
        ops->free(count, address, ops->context);
        return -1;
    }
    void *mapped = ops->map(address, ops->context);
    if (!mapped || ((uintptr_t)mapped & 0xfff)) {
        ops->free(count, address, ops->context);
        return -1;
    }
    *physical = address;
    *virtual = mapped;
    return 0;
}

void xhci_dma_release_halted(const xhci_dma_pages_t *ops,
                             xhci_dma_state_t *state)
{
    if (!ops || !ops->free || !state) return;
    if (state->erst_page)
        ops->free(1, state->erst_physical, ops->context);
    if (state->event_page)
        ops->free(1, state->event_physical, ops->context);
    if (state->command_page)
        ops->free(1, state->command_physical, ops->context);
    if (state->scratch_array) {
        for (uint16_t i = 0; i < state->scratch_allocated; i++)
            ops->free(1, state->scratch_array[i], ops->context);
        ops->free(state->scratch_array_pages,
                  state->scratch_array_physical, ops->context);
    }
    if (state->dcbaa)
        ops->free(1, state->dcbaa_physical, ops->context);
    *state = (xhci_dma_state_t){0};
}

int xhci_dma_alloc(const xhci_caps_t *caps, const xhci_dma_pages_t *ops,
                   xhci_dma_state_t *state)
{
    if (!caps || !ops || !ops->alloc || !ops->free || !ops->map ||
        !state || state->dcbaa || state->scratch_array ||
        state->command_page || state->event_page || state->erst_page ||
        !caps->max_slots || caps->scratchpad_buffers > 1023)
        return -1;
    *state = (xhci_dma_state_t){0};
    void *mapped;
    if (xhci_dma_take(ops, 1, caps->dma_64bit,
                      &state->dcbaa_physical, &mapped) != 0)
        return -1;
    state->dcbaa = mapped;
    memset(state->dcbaa, 0, 4096);

    state->scratch_count = caps->scratchpad_buffers;
    if (state->scratch_count) {
        state->scratch_array_pages =
            (state->scratch_count * sizeof(uint64_t) + 4095) / 4096;
        if (xhci_dma_take(ops, state->scratch_array_pages, caps->dma_64bit,
                          &state->scratch_array_physical, &mapped) != 0)
            goto fail;
        state->scratch_array = mapped;
        memset(state->scratch_array, 0, state->scratch_array_pages * 4096);
        for (uint16_t i = 0; i < state->scratch_count; i++) {
            uint64_t physical;
            if (xhci_dma_take(ops, 1, caps->dma_64bit,
                              &physical, &mapped) != 0)
                goto fail;
            memset(mapped, 0, 4096);
            clflush_range(mapped, 4096);
            state->scratch_array[i] = physical;
            state->scratch_allocated++;
        }
        clflush_range(state->scratch_array,
                      state->scratch_array_pages * 4096);
        state->dcbaa[0] = state->scratch_array_physical;
    }
    clflush_range(state->dcbaa, 4096);
    if (xhci_dma_take(ops, 1, caps->dma_64bit,
                      &state->command_physical, &mapped) != 0)
        goto fail;
    state->command_page = mapped;
    if (xhci_command_ring_init(&state->command_ring, state->command_page,
                               state->command_physical,
                               caps->dma_64bit) != 0)
        goto fail;

    if (xhci_dma_take(ops, 1, caps->dma_64bit,
                      &state->event_physical, &mapped) != 0)
        goto fail;
    state->event_page = mapped;
    if (xhci_dma_take(ops, 1, caps->dma_64bit,
                      &state->erst_physical, &mapped) != 0)
        goto fail;
    state->erst_page = mapped;
    if (xhci_event_ring_init(&state->event_ring, state->event_page,
                             state->event_physical, state->erst_page,
                             state->erst_physical, caps->dma_64bit) != 0)
        goto fail;
    return 0;

fail:
    xhci_dma_release_halted(ops, state);
    return -1;
}
