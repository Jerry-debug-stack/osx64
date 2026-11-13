#include "machine/usb/xhci.h"
#include "lib/timer.h"

static uint32_t xhci_protocol_read32(const volatile uint8_t *base,
                                      uint32_t offset)
{
    return *(const volatile uint32_t *)(base + offset);
}

static void xhci_protocol_write32(volatile uint8_t *base,
                                   uint32_t offset, uint32_t value)
{
    *(volatile uint32_t *)(base + offset) = value;
    (void)xhci_protocol_read32(base, offset);
}

int xhci_parse_protocols(const volatile void *mmio, size_t mapped_bytes,
                         const xhci_caps_t *caps,
                         xhci_port_protocol_t result[256])
{
    if (!mmio || !caps || !result || mapped_bytes < 0x20 ||
        !caps->max_ports)
        return -1;
    const volatile uint8_t *base = mmio;
    uint32_t hcc1 = xhci_protocol_read32(base, XHCI_HCCPARAMS1);
    uint32_t offset = ((hcc1 >> 16) & 0xffffu) * 4u;
    if (!offset) return -1;

    xhci_port_protocol_t ports[256] = {{0}};
    unsigned found = 0;
    for (unsigned cap = 0; cap < 64; cap++) {
        if (offset < 0x20 || offset > mapped_bytes - 4)
            return -1;
        uint32_t header = xhci_protocol_read32(base, offset);
        uint8_t next = (header >> 8) & 0xff;
        uint32_t following = offset + (uint32_t)next * 4;
        if (next && (following <= offset || following > mapped_bytes - 4))
            return -1;
        if ((header & 0xff) == 2) {
            if (offset > mapped_bytes - 16)
                return -1;
            uint32_t name = xhci_protocol_read32(base, offset + 4);
            uint32_t range = xhci_protocol_read32(base, offset + 8);
            uint32_t slot = xhci_protocol_read32(base, offset + 12);
            uint8_t major = header >> 24;
            uint8_t minor = (header >> 16) & 0xff;
            uint8_t first = range & 0xff;
            uint8_t count = (range >> 8) & 0xff;
            uint8_t speed_ids = range >> 28;
            uint32_t end = offset + 16 + (uint32_t)speed_ids * 4;
            if (name != 0x20425355u || (major != 2 && major != 3) ||
                !first || !count ||
                (uint32_t)first + count - 1 > caps->max_ports ||
                end > mapped_bytes || (next && end > following))
                return -1;
            for (uint16_t port = first; port < (uint16_t)first + count;
                 port++) {
                if (ports[port].major) return -1;
                ports[port] = (xhci_port_protocol_t){
                    .major = major,
                    .minor = minor,
                    .slot_type = slot & 0x1f,
                };
            }
            found++;
        }
        if (!next) {
            if (!found || !ports[1].major) return -1;
            for (unsigned port = 0; port < 256; port++)
                result[port] = ports[port];
            return 0;
        }
        offset = following;
    }
    return -1;
}

int xhci_read_root_port(const volatile void *mmio, size_t mapped_bytes,
                        const xhci_caps_t *caps,
                        const xhci_port_protocol_t ports[256],
                        uint8_t port, uint32_t *status)
{
    if (!mmio || !caps || !ports || !status || !port ||
        port > caps->max_ports || !ports[port].major)
        return -1;
    uint64_t offset = (uint64_t)caps->cap_length + XHCI_OP_PORT_BASE +
                      ((uint64_t)port - 1) * XHCI_OP_PORT_STRIDE;
    if (offset + 4 > mapped_bytes) return -1;
    *status = xhci_protocol_read32(mmio, offset);
    return 0;
}

int xhci_reset_usb2_root_port(volatile void *mmio, size_t mapped_bytes,
                              const xhci_caps_t *caps,
                              const xhci_port_protocol_t ports[256],
                              uint8_t port, uint8_t *speed_id)
{
    if (!speed_id || !ports || !port || ports[port].major != 2)
        return -1;
    uint32_t status;
    if (xhci_read_root_port(mmio, mapped_bytes, caps, ports,
                            port, &status) != 0 || !(status & XHCI_PORT_CCS))
        return -1;
    volatile uint8_t *base = mmio;
    uint32_t offset = caps->cap_length + XHCI_OP_PORT_BASE +
                      ((uint32_t)port - 1) * XHCI_OP_PORT_STRIDE;
    if (status & (XHCI_PORT_PRC | XHCI_PORT_PEC)) {
        xhci_protocol_write32(base, offset,
                              (status & XHCI_PORT_NEUTRAL_MASK) |
                              (status & (XHCI_PORT_PRC | XHCI_PORT_PEC)));
    }
    /* A switchable-power port may be off after controller reset. */
    if (!(status & XHCI_PORT_PP)) {
        xhci_protocol_write32(base, offset,
                              (status & XHCI_PORT_NEUTRAL_MASK) |
                              XHCI_PORT_PP);
        hpet_udelay(20000);
        status = xhci_protocol_read32(base, offset);
        if (!(status & XHCI_PORT_PP) || !(status & XHCI_PORT_CCS) ||
            (status & XHCI_PORT_CSC))
            return -1;
    }
    xhci_protocol_write32(base, offset,
                          (status & XHCI_PORT_NEUTRAL_MASK) | XHCI_PORT_PR);
    for (unsigned ms = 0; ms < 1000; ms++) {
        status = xhci_protocol_read32(base, offset);
        if (!(status & XHCI_PORT_CCS) || (status & XHCI_PORT_CSC))
            return -1;
        if (status & XHCI_PORT_PRC) {
            unsigned speed = (status & XHCI_PORT_SPEED_MASK) >> 10;
            if (!(status & XHCI_PORT_PED) || (status & XHCI_PORT_PR) ||
                speed < 1 || speed > 3)
                return -1;
            xhci_protocol_write32(base, offset,
                                  (status & XHCI_PORT_NEUTRAL_MASK) |
                                  XHCI_PORT_PRC | (status & XHCI_PORT_PEC));
            *speed_id = speed;
            return 0;
        }
        hpet_udelay(1000);
    }
    return -1;
}
