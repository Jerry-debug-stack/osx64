#include "machine/usb/xhci.h"
#include "machine/usb/xhci_dma.h"
#include "machine/usb/xhci_device.h"
#include "machine/usb/bot.h"
#include "machine/usb/hub.h"
#include "machine/usb/scan.h"
#include "fs/block.h"
#include "lib/io.h"
#include "lib/string.h"
#include "machine/pcie/pcie.h"
#include "machine/pcie/pcie_type0.h"
#include "mm/mm.h"
#include "view/view.h"
#include "lib/timer.h"
#include "const.h"

#define XHCI_HANDOFF_TIMEOUT_MS 1000
#define XHCI_RESET_TIMEOUT_MS   1000
#define XHCI_COMMAND_TIMEOUT_MS 1000
#define XHCI_BULK_POLL_US        100u
#define XHCI_MMIO_LIMIT_BYTES   65536
#define XHCI_PANTHER_POINT_PCI_ID 0x1e318086u
#define XHCI_PANTHER_POINT_USB2PR 0xd0u
#define XHCI_PANTHER_POINT_USB2PRM 0xd4u
#define XHCI_PANTHER_POINT_USB3_PSSEN 0xd8u
#define XHCI_PANTHER_POINT_USB3PRM 0xdcu
#define XHCI_PANTHER_POINT_PORT_MASK 0xfu

typedef struct xhci_controller_state xhci_controller_state_t;
typedef struct xhci_port_attachment xhci_port_attachment_t;

struct xhci_port_attachment {
    xhci_controller_state_t *controller;
    xhci_port_attachment_t *parent;
    xhci_port_attachment_t *children[USB_HUB_MAX_PORTS + 1];
    uint8_t hub_parked[USB_HUB_MAX_PORTS + 1];
    uint64_t hub_park_retry_after[USB_HUB_MAX_PORTS + 1];
    xhci_port_attachment_t *next_orphan;
    xhci_device_dma_t device;
    block_device_t *disk;
    uint8_t slot;
    uint8_t port;
    uint8_t downstream_port;
    uint8_t failed;
    uint8_t hub_active; /* A retained Hub has no block node. */
    uint16_t vendor_id;
    uint16_t product_id;
    usb_bot_interface_t bot;
    usb_hub_interface_t hub_interface;
    usb_hub_descriptor_t hub;
    uint8_t hub_protocol;
    xhci_hub_interrupt_transfer_t hub_interrupt;
    uint8_t hub_changes[USB_HUB_BITMAP_BYTES];
    uint64_t block_count;
    uint32_t block_size;
    uint32_t next_tag;
    usb_scsi_cache_policy_t cache_policy;
};

struct xhci_controller_state {
    struct xhci_controller_state *next;
    uint32_t pci_address;
    uint64_t mmio_physical;
    volatile void *mmio;
    size_t mapped_bytes;
    xhci_caps_t caps;
    xhci_port_protocol_t ports[256];
    xhci_dma_state_t dma;
    xhci_port_attachment_t *attached[256]; /* one generation per root port */
    uint8_t root_parked[256];
    xhci_port_attachment_t *child_orphans; /* halt not yet confirmed */
    mutex_t io_lock; /* serializes every Slot's command and event ring use */
    uint8_t unrecoverable;
    uint8_t counted;
};

static int xhci_unrecoverable(const xhci_controller_state_t *state)
{
    return __atomic_load_n(&state->unrecoverable, __ATOMIC_ACQUIRE);
}

static void xhci_mark_unrecoverable(xhci_controller_state_t *state)
{
    __atomic_store_n(&state->unrecoverable, 1, __ATOMIC_RELEASE);
}

static xhci_controller_state_t *xhci_controllers;
static unsigned xhci_controller_count;

static uint64_t xhci_kernel_alloc(uint32_t count, void *context)
{
    (void)context;
    return alloc_n_pages_4k(count);
}

static uint64_t xhci_kernel_alloc_dma32(uint32_t count, void *context)
{
    (void)context;
    return alloc_n_pages_4k_dma32(count);
}

static void xhci_kernel_free(uint32_t count, uint64_t physical, void *context)
{
    (void)context;
    free_n_pages_4k(count, physical);
}

static void *xhci_kernel_map(uint64_t physical, void *context)
{
    (void)context;
    return easy_phy2linear(physical);
}

static const xhci_dma_pages_t xhci_kernel_pages = {
    .alloc = xhci_kernel_alloc,
    .free = xhci_kernel_free,
    .map = xhci_kernel_map,
};

static const xhci_dma_pages_t xhci_kernel_pages_dma32 = {
    .alloc = xhci_kernel_alloc_dma32,
    .free = xhci_kernel_free,
    .map = xhci_kernel_map,
};

static const xhci_dma_pages_t *xhci_pages(const xhci_controller_state_t *state)
{
    return state->caps.dma_64bit ? &xhci_kernel_pages :
                                   &xhci_kernel_pages_dma32;
}

static uint32_t xhci_read32(const volatile uint8_t *mmio, uint32_t offset)
{
    return *(const volatile uint32_t *)(mmio + offset);
}

static uint8_t xhci_read8(const volatile uint8_t *mmio, uint32_t offset)
{
    return mmio[offset];
}

static void xhci_write8(volatile uint8_t *mmio, uint32_t offset, uint8_t value)
{
    mmio[offset] = value;
    (void)xhci_read8(mmio, offset);
}

static void xhci_write32(volatile uint8_t *mmio, uint32_t offset,
                          uint32_t value)
{
    *(volatile uint32_t *)(mmio + offset) = value;
    (void)xhci_read32(mmio, offset);
}

static int xhci_map_through(uint64_t phys, volatile void **mmio,
                            size_t *mapped_bytes, uint64_t end)
{
    if (end <= *mapped_bytes) return 0;
    if (end > XHCI_MMIO_LIMIT_BYTES) return -1;
    size_t expanded_bytes = ((size_t)end + 4095u) & ~4095u;
    volatile void *expanded =
        (volatile void *)(uintptr_t)io_remap(phys, expanded_bytes);
    if (!expanded) return -1;
    io_unmap((uintptr_t)*mmio, *mapped_bytes);
    *mmio = expanded;
    *mapped_bytes = expanded_bytes;
    return 0;
}

/* Panther Point firmware may leave switchable ports with EHCI and disable
 * SuperSpeed terminations. Route only ports that its PCI masks allow. Do this
 * before either controller enumerates devices, with USB3 enabled first. */
static void xhci_route_panther_point_ports(uint32_t address)
{
    if (read_pcie(address) != XHCI_PANTHER_POINT_PCI_ID) return;

    uint32_t ss_mask =
        read_pcie(MAKE_PCIE_ADDR_1(address, 0,
                                  XHCI_PANTHER_POINT_USB3PRM)) &
        XHCI_PANTHER_POINT_PORT_MASK;
    uint32_t ss_addr =
        MAKE_PCIE_ADDR_1(address, 0, XHCI_PANTHER_POINT_USB3_PSSEN);
    uint32_t ss_before = read_pcie(ss_addr);
    if (ss_mask)
        write_pcie(ss_addr, ss_before | ss_mask);
    uint32_t ss_after = read_pcie(ss_addr);

    uint32_t usb2_mask =
        read_pcie(MAKE_PCIE_ADDR_1(address, 0,
                                  XHCI_PANTHER_POINT_USB2PRM)) &
        XHCI_PANTHER_POINT_PORT_MASK;
    uint32_t usb2_addr =
        MAKE_PCIE_ADDR_1(address, 0, XHCI_PANTHER_POINT_USB2PR);
    uint32_t usb2_before = read_pcie(usb2_addr);
    if (usb2_mask)
        write_pcie(usb2_addr, usb2_before | usb2_mask);
    uint32_t usb2_after = read_pcie(usb2_addr);

    wb_printf("[ xHCI  ] Intel port routing USB3 %#x->%#x mask %#x; "
              "USB2 %#x->%#x mask %#x\n",
              ss_before, ss_after, ss_mask,
              usb2_before, usb2_after, usb2_mask);
    if (((ss_after & ss_mask) != ss_mask) ||
        ((usb2_after & usb2_mask) != usb2_mask))
        wb_printf("[ xHCI  ] some Intel switchable ports stayed disabled\n");
}

/* The first page contains HCCPARAMS1, but xECP and its linked entries can
 * be elsewhere in the BAR. Map only through the entries we actually read. */
static int xhci_map_extended_caps(uint64_t phys, volatile void **mmio,
                                  size_t *mapped_bytes)
{
    uint32_t hcc1 = xhci_read32(*mmio, XHCI_HCCPARAMS1);
    uint32_t offset = ((hcc1 >> 16) & 0xffffu) * 4u;
    if (!offset) return 0;

    for (unsigned cap = 0; cap < 64; cap++) {
        if (offset < 0x20 ||
            xhci_map_through(phys, mmio, mapped_bytes,
                             (uint64_t)offset + 4) != 0) {
            wb_printf("[ xHCI  ] cannot map xECP %#x (HCCPARAMS1 %#x)\n",
                      offset, hcc1);
            return -1;
        }
        uint32_t header = xhci_read32(*mmio, offset);
        uint8_t id = header & 0xff;
        if (id == 1 || id == 2) {
            uint32_t required = id == 1 ? 8 : 16;
            if (xhci_map_through(phys, mmio, mapped_bytes,
                                 (uint64_t)offset + required) != 0)
                return -1;
            if (id == 2) {
                uint32_t range = xhci_read32(*mmio, offset + 8);
                uint32_t speed_ids = range >> 28;
                if (xhci_map_through(phys, mmio, mapped_bytes,
                                     (uint64_t)offset + 16 + speed_ids * 4) != 0)
                    return -1;
            }
        }
        uint8_t next = (header >> 8) & 0xff;
        if (!next) return 0;
        uint32_t following = offset + (uint32_t)next * 4;
        if (following <= offset) return -1;
        offset = following;
    }
    return -1;
}

static void xhci_clear_root_csc(volatile uint8_t *base,
                                const xhci_caps_t *caps, uint8_t port)
{
    uint32_t offset = caps->cap_length + XHCI_OP_PORT_BASE +
                      (uint32_t)(port - 1) * XHCI_OP_PORT_STRIDE;
    uint32_t status = xhci_read32(base, offset);
    if (status & XHCI_PORT_CSC)
        xhci_write32(base, offset,
                     (status & XHCI_PORT_NEUTRAL_MASK) | XHCI_PORT_CSC);
}

static int xhci_wait_usb3_root_port(volatile uint8_t *base,
                                    uint32_t offset, unsigned port)
{
    uint32_t status = 0;
    for (unsigned attempt = 0; attempt < 2; attempt++) {
        for (int ms = 0; ms < XHCI_RESET_TIMEOUT_MS; ms++) {
            status = xhci_read32(base, offset);
            if ((status & (XHCI_PORT_CCS | XHCI_PORT_PED |
                           XHCI_PORT_PR | XHCI_PORT_PLS_MASK |
                           XHCI_PORT_SPEED_MASK)) ==
                (XHCI_PORT_CCS | XHCI_PORT_PED | (4u << 10))) {
                if (attempt) {
                    xhci_write32(base, offset,
                                 (status & XHCI_PORT_NEUTRAL_MASK) |
                                 (status & (XHCI_PORT_WRC | XHCI_PORT_PRC)));
                    wb_printf("[ xHCI  ] USB3 port %u warm reset complete PORTSC %#x\n",
                              port, status);
                }
                return 0;
            }
            hpet_udelay(1000);
        }
        if (!attempt && (status & (XHCI_PORT_CCS | XHCI_PORT_PP)) ==
                        (XHCI_PORT_CCS | XHCI_PORT_PP)) {
            wb_printf("[ xHCI  ] USB3 port %u not ready PORTSC %#x; warm resetting\n",
                      port, status);
            xhci_write32(base, offset,
                         (status & XHCI_PORT_NEUTRAL_MASK) | XHCI_PORT_WPR);
            continue;
        }
        break;
    }
    wb_printf("[ xHCI  ] USB3 port %u still not ready PORTSC %#x\n",
              port, status);
    return -1;
}

int xhci_parse_caps(const volatile void *mmio, size_t mapped_bytes,
                    xhci_caps_t *result)
{
    if (!mmio || !result || mapped_bytes < 0x20) return -1;
    const volatile uint8_t *base = mmio;
    uint32_t capbase = xhci_read32(base, XHCI_CAPLENGTH);
    uint8_t cap_length = capbase & 0xff;
    uint16_t version = capbase >> 16;
    if (cap_length < 0x20 || (cap_length & 3) ||
        (size_t)cap_length + XHCI_OP_PAGESIZE + 4 > mapped_bytes ||
        version < 0x100 || version > 0x120)
        return -1;

    uint32_t hcs1 = xhci_read32(base, XHCI_HCSPARAMS1);
    uint32_t hcs2 = xhci_read32(base, XHCI_HCSPARAMS2);
    uint32_t hcc1 = xhci_read32(base, XHCI_HCCPARAMS1);
    uint32_t doorbell = xhci_read32(base, XHCI_DBOFF) & ~3u;
    uint32_t runtime = xhci_read32(base, XHCI_RTSOFF) & ~31u;
    uint32_t pages = xhci_read32(base, cap_length + XHCI_OP_PAGESIZE);
    uint8_t slots = hcs1 & 0xff;
    uint16_t interrupters = (hcs1 >> 8) & 0x7ff;
    uint8_t ports = hcs1 >> 24;
    if (!slots || !interrupters || !ports || !doorbell || !runtime ||
        doorbell < cap_length || runtime < cap_length || !(pages & 1))
        return -1;

    *result = (xhci_caps_t){
        .cap_length = cap_length,
        .version = version,
        .max_slots = slots,
        .max_interrupters = interrupters,
        .max_ports = ports,
        .context_bytes = (hcc1 & (1u << 2)) ? 64 : 32,
        .scratchpad_buffers = (((hcs2 >> 21) & 0x1fu) << 5) |
                              ((hcs2 >> 27) & 0x1fu),
        .dma_64bit = hcc1 & 1u,
        .doorbell_offset = doorbell,
        .runtime_offset = runtime,
    };
    return 0;
}

static int xhci_take_legacy_ownership(volatile uint8_t *base, size_t mapped)
{
    uint32_t hcc1 = xhci_read32(base, XHCI_HCCPARAMS1);
    uint32_t offset = ((hcc1 >> 16) & 0xffff) * 4u;
    if (!offset) return 0; /* no extended capability list */

    for (int cap = 0; cap < 64; cap++) {
        if (offset < 0x20 || offset > mapped - 4) {
            wb_printf("[ xHCI  ] invalid xECP offset %#x (HCCPARAMS1 %#x, mapped %#x)\n",
                      offset, hcc1, (uint32_t)mapped);
            return -1;
        }
        uint32_t header = xhci_read32(base, offset);
        uint8_t id = header & 0xff;
        uint8_t next = (header >> 8) & 0xff;
        if (id == 1) { /* USB Legacy Support, xHCI 1.2 §7.1 */
            if (offset > mapped - 8) {
                wb_printf("[ xHCI  ] truncated USBLEGSUP at xECP %#x\n",
                          offset);
                return -1;
            }
            /* BIOS and OS semaphores occupy different bytes. A dword write
             * could overwrite a concurrent BIOS ownership transition. */
            xhci_write8(base, offset + 3,
                        xhci_read8(base, offset + 3) | 1u);
            int owned = 0;
            for (int ms = 0; ms < XHCI_HANDOFF_TIMEOUT_MS; ms++) {
                uint32_t value = xhci_read32(base, offset);
                if ((value & XHCI_LEGACY_OS) &&
                    !(value & XHCI_LEGACY_BIOS)) {
                    owned = 1;
                    break;
                }
                mdelay(1);
            }
            if (!owned) {
                wb_printf("[ xHCI  ] BIOS handoff timeout USBLEGSUP %#x\n",
                          xhci_read32(base, offset));
                xhci_write8(base, offset + 3,
                            xhci_read8(base, offset + 3) & ~1u);
                return -1;
            }
            /* Preserve defined non-SMI fields, disable SMI enables and
             * clear the write-one-to-clear event status bits. */
            uint32_t control = xhci_read32(base, offset + 4);
            xhci_write32(base, offset + 4,
                         (control & 0x000e1feeu) | 0xe0000000u);
            return 0;
        }
        if (!next) return 0;
        uint32_t following = offset + (uint32_t)next * 4;
        if (following <= offset || following > mapped - 4) {
            wb_printf("[ xHCI  ] invalid xECP link %#x -> %#x (header %#x)\n",
                      offset, following, header);
            return -1;
        }
        offset = following;
    }
    wb_printf("[ xHCI  ] xECP chain exceeds 64 entries (HCCPARAMS1 %#x)\n",
              hcc1);
    return -1;
}

int xhci_prepare_controller(volatile void *mmio, size_t mapped_bytes,
                             const xhci_caps_t *caps)
{
    if (!mmio || !caps || mapped_bytes < 0x100 ||
        (size_t)caps->cap_length + XHCI_OP_USBSTS + 4 > mapped_bytes)
        return -1;
    volatile uint8_t *base = mmio;
    if (xhci_take_legacy_ownership(base, mapped_bytes) != 0) return -1;
    uint32_t op = caps->cap_length;
    int ready = 0;
    for (int ms = 0; ms < XHCI_RESET_TIMEOUT_MS; ms++) {
        if (!(xhci_read32(base, op + XHCI_OP_USBSTS) & XHCI_STS_CNR)) {
            ready = 1;
            break;
        }
        mdelay(1);
    }
    if (!ready) {
        wb_printf("[ xHCI  ] controller-not-ready timeout USBSTS %#x\n",
                  xhci_read32(base, op + XHCI_OP_USBSTS));
        return -1;
    }

    uint32_t cmd = xhci_read32(base, op + XHCI_OP_USBCMD);
    xhci_write32(base, op + XHCI_OP_USBCMD, cmd & ~XHCI_CMD_RUN);
    int halted = 0;
    for (int ms = 0; ms < XHCI_RESET_TIMEOUT_MS; ms++) {
        if (xhci_read32(base, op + XHCI_OP_USBSTS) & XHCI_STS_HALTED) {
            halted = 1;
            break;
        }
        mdelay(1);
    }
    if (!halted) {
        wb_printf("[ xHCI  ] halt timeout USBSTS %#x\n",
                  xhci_read32(base, op + XHCI_OP_USBSTS));
        return -1;
    }
    xhci_write32(base, op + XHCI_OP_USBCMD,
                 (cmd & ~XHCI_CMD_RUN) | XHCI_CMD_HCRST);
    for (int ms = 0; ms < XHCI_RESET_TIMEOUT_MS; ms++) {
        uint32_t current_cmd = xhci_read32(base, op + XHCI_OP_USBCMD);
        uint32_t status = xhci_read32(base, op + XHCI_OP_USBSTS);
        if (!(current_cmd & XHCI_CMD_HCRST) &&
            !(status & XHCI_STS_CNR) &&
            (status & XHCI_STS_HALTED))
            return 0;
        mdelay(1);
    }
    wb_printf("[ xHCI  ] reset timeout USBCMD %#x USBSTS %#x\n",
              xhci_read32(base, op + XHCI_OP_USBCMD),
              xhci_read32(base, op + XHCI_OP_USBSTS));
    return -1;
}

int xhci_install_dcbaa(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps, uint64_t physical)
{
    if (!mmio || !caps || !physical || (physical & 63) ||
        (!caps->dma_64bit && physical > UINT32_MAX) ||
        (size_t)caps->cap_length + XHCI_OP_DCBAAP + 8 > mapped_bytes)
        return -1;
    volatile uint8_t *base = mmio;
    if (!(xhci_read32(base, caps->cap_length + XHCI_OP_USBSTS) &
          XHCI_STS_HALTED))
        return -1;
    uint32_t offset = caps->cap_length + XHCI_OP_DCBAAP;
    if (caps->dma_64bit) {
        *(volatile uint64_t *)(base + offset) = physical;
        if (*(volatile uint64_t *)(base + offset) != physical)
            return -1;
    } else {
        xhci_write32(base, offset, (uint32_t)physical);
        if (xhci_read32(base, offset) != (uint32_t)physical)
            return -1;
    }
    return 0;
}

static void xhci_write_address(volatile uint8_t *base, uint32_t offset,
                               uint64_t physical, int dma_64bit)
{
    if (dma_64bit) {
        *(volatile uint64_t *)(base + offset) = physical;
        (void)*(volatile uint64_t *)(base + offset);
    } else {
        xhci_write32(base, offset, (uint32_t)physical);
    }
}

static uint64_t xhci_read_address(const volatile uint8_t *base,
                                  uint32_t offset, int dma_64bit)
{
    if (dma_64bit)
        return *(const volatile uint64_t *)(base + offset);
    return xhci_read32(base, offset);
}

int xhci_configure_rings(volatile void *mmio, size_t mapped_bytes,
                         const xhci_caps_t *caps,
                         const xhci_dma_state_t *dma)
{
    if (!mmio || !caps || !dma || !dma->dcbaa || !dma->command_page ||
        !dma->event_page || !dma->erst_page ||
        !caps->max_slots || !dma->dcbaa_physical ||
        !dma->command_physical ||
        !dma->event_physical || !dma->erst_physical ||
        (dma->command_physical & 63) || (dma->event_physical & 63) ||
        (dma->erst_physical & 63) ||
        (!caps->dma_64bit &&
         (dma->command_physical > UINT32_MAX ||
          dma->event_physical > UINT32_MAX ||
          dma->erst_physical > UINT32_MAX)) ||
        (size_t)caps->cap_length + XHCI_OP_CONFIG + 4 > mapped_bytes ||
        (uint64_t)caps->runtime_offset + XHCI_RT_ERDP + 8 > mapped_bytes ||
        (uint64_t)caps->doorbell_offset + 4 > mapped_bytes) {
        wb_printf("[ xHCI  ] ring prerequisites invalid (mapped %#lx, runtime %#x, doorbell %#x)\n",
                  (uint64_t)mapped_bytes, caps ? caps->runtime_offset : 0,
                  caps ? caps->doorbell_offset : 0);
        return -1;
    }
    volatile uint8_t *base = mmio;
    uint32_t status = xhci_read32(base, caps->cap_length + XHCI_OP_USBSTS);
    if (!(status & XHCI_STS_HALTED) || (status & XHCI_STS_CNR)) {
        wb_printf("[ xHCI  ] rings require halted and ready USBSTS %#x\n",
                  status);
        return -1;
    }
    uint64_t observed = xhci_read_address(base,
                            caps->cap_length + XHCI_OP_DCBAAP,
                            caps->dma_64bit) & ~63ull;
    if (observed != dma->dcbaa_physical) {
        wb_printf("[ xHCI  ] DCBAAP changed: read %#lx expected %#lx\n",
                  observed, dma->dcbaa_physical);
        return -1;
    }

    uint32_t config_offset = caps->cap_length + XHCI_OP_CONFIG;
    uint32_t config = xhci_read32(base, config_offset);
    xhci_write32(base, config_offset,
                 (config & ~0xffu) | caps->max_slots);
    uint32_t slots = xhci_read32(base, config_offset) & 0xffu;
    if (slots != caps->max_slots) {
        wb_printf("[ xHCI  ] CONFIG readback: slots %u expected %u\n",
                  slots, caps->max_slots);
        return -1;
    }

    uint32_t crcr = caps->cap_length + XHCI_OP_CRCR;
    /* CRCR.Command Ring Pointer reads as zero by specification, even after
     * a successful write. Its first use is checked by the No Op completion. */
    xhci_write_address(base, crcr, dma->command_physical | 1u,
                       caps->dma_64bit);

    uint32_t runtime = caps->runtime_offset;
    xhci_write32(base, runtime + XHCI_RT_ERSTSZ, 1);
    uint32_t erst_size = xhci_read32(base, runtime + XHCI_RT_ERSTSZ) & 0xffffu;
    if (erst_size != 1) {
        wb_printf("[ xHCI  ] ERSTSZ readback: %#x expected 1\n", erst_size);
        return -1;
    }
    xhci_write_address(base, runtime + XHCI_RT_ERDP,
                       dma->event_physical, caps->dma_64bit);
    observed = xhci_read_address(base, runtime + XHCI_RT_ERDP,
                                 caps->dma_64bit) & ~15ull;
    if (observed != dma->event_physical) {
        wb_printf("[ xHCI  ] ERDP readback: %#lx expected %#lx\n",
                  observed, dma->event_physical);
        return -1;
    }
    /* ERSTBA is last: writing it enables the event-ring state machine. */
    xhci_write_address(base, runtime + XHCI_RT_ERSTBA,
                       dma->erst_physical, caps->dma_64bit);
    observed = xhci_read_address(base, runtime + XHCI_RT_ERSTBA,
                                 caps->dma_64bit) & ~63ull;
    if (observed != dma->erst_physical) {
        wb_printf("[ xHCI  ] ERSTBA readback: %#lx expected %#lx\n",
                  observed, dma->erst_physical);
        return -1;
    }
    return 0;
}

static int xhci_wait_halted(volatile uint8_t *base, uint32_t op, int halted)
{
    for (int ms = 0; ms < XHCI_RESET_TIMEOUT_MS; ms++) {
        int current = !!(xhci_read32(base, op + XHCI_OP_USBSTS) &
                         XHCI_STS_HALTED);
        if (current == halted) return 0;
        hpet_udelay(1000);
    }
    return -1;
}

/* Called under the controller I/O lock. A Hub TD may finish while another
 * Slot's command, EP0 or BOT transfer owns the synchronous wait. */
static int xhci_route_hub_event(xhci_dma_state_t *dma,
                                 const xhci_trb_t *event)
{
    xhci_controller_state_t *state = dma->event_context;
    if (!state || ((event->control >> 10) & 0x3fu) !=
                      XHCI_TRB_TYPE_TRANSFER_EVENT)
        return 0;
    uint8_t slot = event->control >> 24;
    uint8_t dci = (event->control >> 16) & 0x1fu;
    for (unsigned port = 1; port <= state->caps.max_ports; port++) {
        xhci_port_attachment_t *attached = state->attached[port];
        if (!attached || attached->slot != slot ||
            dci != attached->device.interrupt_in_dci)
            continue;
        if (!attached->hub_active || !attached->device.interrupt_pending)
            return -1;
        if (event->parameter != attached->hub_interrupt.trb_physical ||
            (event->control & (1u << 2)))
            return -1;
        unsigned code = event->status >> 24;
        if (code != XHCI_COMPLETION_SUCCESS &&
            code != XHCI_COMPLETION_SHORT_PACKET) {
            attached->failed = 1;
            return 1; /* Stop/Reset the endpoint during Hub detach. */
        }
        if (xhci_hub_interrupt_event(&attached->device, slot, event,
                                      &attached->hub_interrupt) != 0)
            return -1;
        unsigned bytes = (attached->hub.ports + 1 + 7) / 8;
        if (attached->hub_interrupt.actual != bytes) {
            attached->failed = 1;
            return 1;
        }
        for (unsigned i = 0; i < bytes; i++)
            attached->hub_changes[i] |=
                attached->device.interrupt_data[i];
        return 1;
    }
    return 0;
}

/* Return only events still owned by the synchronous caller. */
static int xhci_poll_event(volatile uint8_t *base,
                            const xhci_caps_t *caps,
                            xhci_dma_state_t *dma, xhci_trb_t *event)
{
    for (;;) {
        int ready = xhci_event_ring_poll(&dma->event_ring, event);
        if (ready <= 0) return ready;
        xhci_write_address(base, caps->runtime_offset + XHCI_RT_ERDP,
                           xhci_event_ring_dequeue_phys(&dma->event_ring) | 8u,
                           caps->dma_64bit);
        int routed = xhci_route_hub_event(dma, event);
        if (routed < 0) {
            /* The event has left the shared ring but no TD can own it.
             * Every synchronous waiter must now stop using this xHC. */
            xhci_controller_state_t *state = dma->event_context;
            if (state) xhci_mark_unrecoverable(state);
            return -1;
        }
        if (!routed) return 1;
    }
}

/* Caller has started the controller and enabled PCI bus mastering. Return a
 * completion code only after a matching command event was consumed.
 * Timeout, wrong pointer, or a broken ring must never look like a USB error. */
static int xhci_execute_command_completion(volatile uint8_t *base,
                                            const xhci_caps_t *caps,
                                            xhci_dma_state_t *dma,
                                            const xhci_trb_t *command,
                                            uint8_t *slot_id,
                                            uint8_t *completion_code)
{
    uint64_t command_physical;
    if (!slot_id || !completion_code ||
        xhci_command_ring_enqueue(&dma->command_ring, command,
                                   &command_physical) != 0)
        return -1;
    xhci_write32(base, caps->doorbell_offset, 0);

    for (int ms = 0; ms < XHCI_COMMAND_TIMEOUT_MS; ms++) {
        uint32_t status = xhci_read32(base,
                                      caps->cap_length + XHCI_OP_USBSTS);
        if (status & (XHCI_STS_HSE | XHCI_STS_HCE | XHCI_STS_HALTED))
            break;
        xhci_trb_t event;
        int ready = xhci_poll_event(base, caps, dma, &event);
        if (ready < 0) break;
        if (ready) {
            if (((event.control >> 10) & 0x3fu) ==
                XHCI_TRB_TYPE_COMMAND_COMPLETION) {
                if (event.parameter != command_physical ||
                    xhci_command_ring_retire(&dma->command_ring,
                                              command_physical) != 0)
                    return -1;
                *slot_id = event.control >> 24;
                *completion_code = event.status >> 24;
                return 0;
            }
        }
        hpet_udelay(1000);
    }
    return -1;
}

static int xhci_execute_command(volatile uint8_t *base,
                                 const xhci_caps_t *caps,
                                 xhci_dma_state_t *dma,
                                 const xhci_trb_t *command,
                                 uint8_t *slot_id)
{
    uint8_t code = 0;
    return xhci_execute_command_completion(base, caps, dma, command,
                                           slot_id, &code) == 0 &&
           code == XHCI_COMPLETION_SUCCESS ? 0 : -1;
}

/* Stop may produce a final Transfer Event before its Command Completion.
 * The controller I/O lock permits only one in-flight command/TD sequence;
 * an event for another Slot means that ownership is no longer proven. */
static int xhci_stop_endpoint_command(volatile uint8_t *base,
                                       const xhci_caps_t *caps,
                                       xhci_dma_state_t *dma,
                                       const xhci_device_dma_t *device,
                                       uint8_t slot, uint8_t dci,
                                       uint8_t *completion_code)
{
    xhci_trb_t stop = {
        .control = (XHCI_TRB_TYPE_STOP_ENDPOINT << 10) |
                   ((uint32_t)dci << 16) | ((uint32_t)slot << 24),
    };
    uint64_t command_physical;
    if (!completion_code ||
        xhci_command_ring_enqueue(&dma->command_ring, &stop,
                                   &command_physical) != 0)
        return -1;
    xhci_write32(base, caps->doorbell_offset, 0);
    for (int ms = 0; ms < XHCI_COMMAND_TIMEOUT_MS; ms++) {
        uint32_t status = xhci_read32(base,
                                      caps->cap_length + XHCI_OP_USBSTS);
        if (status & (XHCI_STS_HSE | XHCI_STS_HCE | XHCI_STS_HALTED))
            break;
        xhci_trb_t event;
        int ready = xhci_poll_event(base, caps, dma, &event);
        if (ready < 0) break;
        if (ready) {
            unsigned type = (event.control >> 10) & 0x3fu;
            if (type == XHCI_TRB_TYPE_COMMAND_COMPLETION) {
                if (event.parameter != command_physical ||
                    xhci_command_ring_retire(&dma->command_ring,
                                              command_physical) != 0 ||
                    (event.control >> 24) != slot)
                    return -1;
                *completion_code = event.status >> 24;
                return 0;
            }
            if (type == XHCI_TRB_TYPE_TRANSFER_EVENT) {
                uint64_t ring = dci == 1 ? device->ep0_physical :
                                dci == device->interrupt_in_dci ?
                                device->interrupt_in_physical :
                                dci == device->bulk_in_dci ?
                                device->bulk_in_physical :
                                device->bulk_out_physical;
                if ((event.control >> 24) != slot ||
                    ((event.control >> 16) & 0x1fu) != dci ||
                    event.parameter < ring ||
                    event.parameter - ring >= 4096 ||
                    ((event.parameter - ring) & 15u) ||
                    !(event.status >> 24))
                    return -1;
            }
        }
        hpet_udelay(1000);
    }
    return -1;
}

static int xhci_quiesce_pending_endpoint(volatile uint8_t *base,
                                          const xhci_caps_t *caps,
                                          xhci_dma_state_t *dma,
                                          xhci_device_dma_t *device,
                                          uint8_t slot, uint8_t dci)
{
    if (!dci || dci > 31 || !device->output) return -1;
    uint32_t *ep = device->output +
                   (unsigned)dci * caps->context_bytes / sizeof(uint32_t);
    clflush_range(ep, caps->context_bytes);
    unsigned state = ep[0] & 7u;
    if (state == 1) {
        uint8_t code = 0;
        if (xhci_stop_endpoint_command(base, caps, dma, device,
                                       slot, dci, &code) != 0)
            return -1;
        clflush_range(ep, caps->context_bytes);
        if (code == XHCI_COMPLETION_SUCCESS && (ep[0] & 7u) == 3)
            return 0;
        if (code != XHCI_COMPLETION_CONTEXT_STATE_ERROR)
            return -1;
        state = ep[0] & 7u;
    }
    if (state == 3) return 0;
    if (state != 2) return -1;
    xhci_trb_t reset = {
        .control = (XHCI_TRB_TYPE_RESET_ENDPOINT << 10) |
                   ((uint32_t)dci << 16) | ((uint32_t)slot << 24),
    };
    uint8_t returned_slot = 0;
    if (xhci_execute_command(base, caps, dma, &reset,
                              &returned_slot) != 0 || returned_slot != slot)
        return -1;
    clflush_range(ep, caps->context_bytes);
    return (ep[0] & 7u) == 3 ? 0 : -1;
}

static int xhci_quiesce_pending_device(volatile uint8_t *base,
                                        const xhci_caps_t *caps,
                                        xhci_dma_state_t *dma,
                                        xhci_device_dma_t *device,
                                        uint8_t slot)
{
    if (device->ep0_pending &&
        xhci_quiesce_pending_endpoint(base, caps, dma, device,
                                      slot, 1) != 0)
        return -1;
    if (device->bulk_pending &&
        xhci_quiesce_pending_endpoint(base, caps, dma, device, slot,
                                      device->bulk_pending_dci) != 0)
        return -1;
    if (device->interrupt_pending &&
        xhci_quiesce_pending_endpoint(base, caps, dma, device, slot,
                                      device->interrupt_in_dci) != 0)
        return -1;
    return 0;
}

/* Keep all DMA pages until HCHalted even if a control wait fails. */
static int xhci_wait_ep0(volatile uint8_t *base,
                          const xhci_caps_t *caps,
                          xhci_dma_state_t *dma,
                          xhci_device_dma_t *device, uint8_t slot,
                          xhci_ep0_transfer_t *transfer)
{
    xhci_write32(base, caps->doorbell_offset + (uint32_t)slot * 4, 1);
    for (int ms = 0; ms < XHCI_COMMAND_TIMEOUT_MS; ms++) {
        uint32_t status = xhci_read32(base,
                                      caps->cap_length + XHCI_OP_USBSTS);
        if (status & (XHCI_STS_HSE | XHCI_STS_HCE | XHCI_STS_HALTED))
            break;
        xhci_trb_t event;
        int ready = xhci_poll_event(base, caps, dma, &event);
        if (ready < 0) break;
        if (ready) {
            if (((event.control >> 10) & 0x3fu) ==
                XHCI_TRB_TYPE_TRANSFER_EVENT) {
                if (xhci_ep0_control_event(device, slot, &event,
                                           transfer) != 0)
                    return -1;
                if (transfer->complete) return 0;
            }
        }
        hpet_udelay(1000);
    }
    return -1;
}

static int xhci_control_in(volatile uint8_t *base,
                            const xhci_caps_t *caps,
                            xhci_dma_state_t *dma,
                            xhci_device_dma_t *device,
                            uint8_t slot, uint8_t request_type,
                            uint8_t request, uint16_t value,
                            uint16_t index, uint16_t length,
                            uint16_t *received)
{
    xhci_ep0_transfer_t transfer;
    if (!received ||
        xhci_ep0_prepare_control_in_type(device, request_type, request,
                                         value, index, length,
                                         &transfer) != 0 ||
        xhci_wait_ep0(base, caps, dma, device, slot, &transfer) != 0)
        return -1;
    clflush_range(device->data, length);
    *received = transfer.actual;
    return 0;
}

static int xhci_get_descriptor(volatile uint8_t *base,
                                const xhci_caps_t *caps,
                                xhci_dma_state_t *dma,
                                xhci_device_dma_t *device,
                                uint8_t slot, uint16_t value,
                                uint16_t length, uint16_t *received)
{
    return xhci_control_in(base, caps, dma, device, slot, 0x80,
                            6, value, 0, length, received);
}

/* USB2 low/full-speed address contexts begin with EP0 MPS 8. For full speed,
 * the first eight descriptor bytes may require an Evaluate Context update. */
static int xhci_read_usb2_ep0_packet(volatile uint8_t *base,
                                      const xhci_caps_t *caps,
                                      xhci_dma_state_t *dma,
                                      xhci_device_dma_t *device,
                                      uint8_t slot, uint8_t speed,
                                      uint16_t *packet)
{
    uint16_t received = 0;
    if (!packet || (speed != 1 && speed != 2) ||
        xhci_get_descriptor(base, caps, dma, device, slot,
                            0x0100, 8, &received) != 0 ||
        received != 8 || device->data[0] != 18 || device->data[1] != 1)
        return -1;
    uint8_t actual = device->data[7];
    if ((speed == 2 && actual != 8) ||
        (speed == 1 && actual != 8 && actual != 16 &&
         actual != 32 && actual != 64))
        return -1;
    if (actual != 8) {
        if (xhci_device_prepare_ep0_evaluate(caps, device, actual) != 0)
            return -1;
        xhci_trb_t evaluate = {
            .parameter = device->input_physical,
            .control = (XHCI_TRB_TYPE_EVALUATE_CONTEXT << 10) |
                       ((uint32_t)slot << 24),
        };
        uint8_t returned_slot = 0;
        if (xhci_execute_command(base, caps, dma, &evaluate,
                                  &returned_slot) != 0 ||
            returned_slot != slot)
            return -1;
        uint32_t *output_ep0 = device->output + caps->context_bytes / 4;
        clflush_range(output_ep0, caps->context_bytes);
        if ((output_ep0[1] >> 16) != actual) return -1;
        wb_printf("[ xHCI  ] slot %d EP0 Evaluate Context 8->%d completed\n",
                  slot, actual);
    }
    *packet = actual;
    return 0;
}

static int xhci_set_configuration(volatile uint8_t *base,
                                   const xhci_caps_t *caps,
                                   xhci_dma_state_t *dma,
                                   xhci_device_dma_t *device,
                                   uint8_t slot, uint8_t configuration)
{
    xhci_ep0_transfer_t transfer;
    if (!configuration ||
        xhci_ep0_prepare_no_data(device, 9, configuration, 0,
                                  &transfer) != 0)
        return -1;
    return xhci_wait_ep0(base, caps, dma, device, slot, &transfer);
}

static int xhci_hub_port_feature(volatile uint8_t *base,
                                  const xhci_caps_t *caps,
                                  xhci_dma_state_t *dma,
                                  xhci_device_dma_t *device,
                                  uint8_t slot, uint8_t port,
                                  uint8_t request, uint16_t feature)
{
    xhci_ep0_transfer_t transfer;
    if (!port ||
        (request != USB_HUB_REQ_SET_FEATURE &&
         request != USB_HUB_REQ_CLEAR_FEATURE) ||
        xhci_ep0_prepare_no_data_type(device, 0x23, request, feature,
                                       port, &transfer) != 0)
        return -1;
    return xhci_wait_ep0(base, caps, dma, device, slot, &transfer);
}

static int xhci_hub_port_status(volatile uint8_t *base,
                                 const xhci_caps_t *caps,
                                 xhci_dma_state_t *dma,
                                 xhci_device_dma_t *device,
                                 uint8_t slot, uint8_t port,
                                 uint16_t *status, uint16_t *change)
{
    uint16_t received = 0;
    if (!port || !status || !change ||
        xhci_control_in(base, caps, dma, device, slot, 0xa3,
                         USB_HUB_REQ_GET_STATUS, 0, port, 4,
                         &received) != 0 || received != 4)
        return -1;
    *status = (uint16_t)device->data[0] |
              ((uint16_t)device->data[1] << 8);
    *change = (uint16_t)device->data[2] |
              ((uint16_t)device->data[3] << 8);
    return 0;
}

/* USB 2.0 §11.24.2.1/6: Hub status uses recipient Hub (port zero), not the
 * port-status request and feature selectors used for downstream ports. */
static int xhci_hub_status(volatile uint8_t *base,
                            const xhci_caps_t *caps,
                            xhci_dma_state_t *dma,
                            xhci_device_dma_t *device,
                            uint8_t slot, uint16_t *status,
                            uint16_t *change)
{
    uint16_t received = 0;
    if (!status || !change ||
        xhci_control_in(base, caps, dma, device, slot, 0xa0,
                         USB_HUB_REQ_GET_STATUS, 0, 0, 4,
                         &received) != 0 || received != 4)
        return -1;
    *status = (uint16_t)device->data[0] |
              ((uint16_t)device->data[1] << 8);
    *change = (uint16_t)device->data[2] |
              ((uint16_t)device->data[3] << 8);
    return 0;
}

static int xhci_hub_clear_change(volatile uint8_t *base,
                                  const xhci_caps_t *caps,
                                  xhci_dma_state_t *dma,
                                  xhci_device_dma_t *device,
                                  uint8_t slot, uint16_t feature)
{
    xhci_ep0_transfer_t transfer;
    if (xhci_ep0_prepare_no_data_type(device, 0x20,
                                       USB_HUB_REQ_CLEAR_FEATURE,
                                       feature, 0, &transfer) != 0)
        return -1;
    return xhci_wait_ep0(base, caps, dma, device, slot, &transfer);
}

static int xhci_hub_ack_changes(volatile uint8_t *base,
                                 const xhci_caps_t *caps,
                                 xhci_dma_state_t *dma,
                                 xhci_device_dma_t *device,
                                 uint8_t slot, uint8_t port,
                                 uint16_t change)
{
    const uint16_t masks[] = {
        USB_HUB_PORT_CONNECTION, USB_HUB_PORT_ENABLE,
        USB_HUB_PORT_SUSPEND, USB_HUB_PORT_OVER_CURRENT,
        USB_HUB_PORT_RESET,
    };
    const uint16_t features[] = {
        USB_HUB_FEAT_C_CONNECTION, USB_HUB_FEAT_C_ENABLE,
        USB_HUB_FEAT_C_SUSPEND, USB_HUB_FEAT_C_OVER_CURRENT,
        USB_HUB_FEAT_C_RESET,
    };
    for (unsigned i = 0; i < 5; i++)
        if ((change & masks[i]) &&
            xhci_hub_port_feature(base, caps, dma, device, slot, port,
                                  USB_HUB_REQ_CLEAR_FEATURE,
                                  features[i]) != 0)
            return -1;
    return 0;
}

/* A Hub owns reset signaling for its downstream ports. The child is still
 * unaddressed here; only the post-reset speed and enabled state are known. */
static int xhci_hub_reset_port(volatile uint8_t *base,
                                const xhci_caps_t *caps,
                                xhci_dma_state_t *dma,
                                xhci_device_dma_t *device,
                                uint8_t slot, uint8_t port)
{
    uint16_t status, change;
    /* A new connection change restarts the debounce interval. */
    unsigned stable;
    for (stable = 0; stable < 5; stable++) {
        mdelay(100);
        if (xhci_hub_port_status(base, caps, dma, device, slot, port,
                                 &status, &change) != 0 ||
            xhci_hub_ack_changes(base, caps, dma, device, slot, port,
                                  change) != 0)
            return -1;
        if (!(change & USB_HUB_PORT_CONNECTION)) break;
    }
    if (stable == 5) return -1;
    if (!(status & USB_HUB_PORT_CONNECTION)) return 0;
    if (!(status & USB_HUB_PORT_POWER) ||
        (status & USB_HUB_PORT_OVER_CURRENT))
        return -1;
    if (xhci_hub_port_feature(base, caps, dma, device, slot, port,
                              USB_HUB_REQ_SET_FEATURE,
                              USB_HUB_FEAT_PORT_RESET) != 0)
        return -1;

    for (unsigned attempt = 0; attempt < 100; attempt++) {
        mdelay(10);
        if (xhci_hub_port_status(base, caps, dma, device, slot, port,
                                 &status, &change) != 0)
            return -1;
        if (!(status & USB_HUB_PORT_CONNECTION)) {
            return xhci_hub_ack_changes(base, caps, dma, device, slot,
                                         port, change);
        }
        if (!(change & USB_HUB_PORT_RESET)) continue;
        if (xhci_hub_ack_changes(base, caps, dma, device, slot, port,
                                  change) != 0 ||
            !(status & USB_HUB_PORT_ENABLE) ||
            (status & USB_HUB_PORT_RESET) ||
            !(status & USB_HUB_PORT_POWER) ||
            (status & USB_HUB_PORT_OVER_CURRENT) ||
            ((status & (USB_HUB_PORT_LOW_SPEED |
                        USB_HUB_PORT_HIGH_SPEED)) ==
             (USB_HUB_PORT_LOW_SPEED | USB_HUB_PORT_HIGH_SPEED)))
            return -1;
        uint8_t speed = (status & USB_HUB_PORT_HIGH_SPEED) ? 3 :
                        (status & USB_HUB_PORT_LOW_SPEED) ? 2 : 1;
        mdelay(10); /* USB 2.0 reset recovery before addressing the child. */
        wb_printf("[ xHCI  ] hub slot %d port %d reset status %#x speed-id %d\n",
                  slot, port, status, speed);
        return 0;
    }
    return -1;
}

static int xhci_hub_power_ports(volatile uint8_t *base,
                                 const xhci_caps_t *caps,
                                 xhci_dma_state_t *dma,
                                 xhci_device_dma_t *device,
                                 uint8_t slot,
                                 const usb_hub_descriptor_t *hub)
{
    for (uint8_t port = 1; port <= hub->ports; port++)
        if (xhci_hub_port_feature(base, caps, dma, device, slot, port,
                                  USB_HUB_REQ_SET_FEATURE,
                                  USB_HUB_FEAT_PORT_POWER) != 0)
            return -1;
    mdelay((uint32_t)hub->power_good_2ms * 2 + 20);
    for (uint8_t port = 1; port <= hub->ports; port++) {
        uint16_t status, change;
        if (xhci_hub_port_status(base, caps, dma, device, slot, port,
                                 &status, &change) != 0 ||
            !(status & USB_HUB_PORT_POWER))
            return -1;
        if (status & USB_HUB_PORT_CONNECTION)
            wb_printf("[ xHCI  ] hub slot %d port %d connected status %#x change %#x\n",
                      slot, port, status, change);
        if (xhci_hub_ack_changes(base, caps, dma, device, slot, port,
                                  change) != 0)
            return -1;
        if (change & 0x1fu) {
            uint16_t after_status, after_change;
            if (xhci_hub_port_status(base, caps, dma, device, slot, port,
                                     &after_status, &after_change) != 0)
                return -1;
            wb_printf("[ xHCI  ] hub slot %d port %d after ack status %#x change %#x\n",
                      slot, port, after_status, after_change);
        }
        if ((status & USB_HUB_PORT_CONNECTION) &&
            xhci_hub_reset_port(base, caps, dma, device, slot, port) != 0)
            return -1;
    }
    return 0;
}

/* One serialized bulk request. An error leaves the TD pending; the caller
 * must recover or stop the endpoint before submitting another request. */
static int xhci_probe_bulk(volatile uint8_t *base,
                            const xhci_caps_t *caps,
                            xhci_dma_state_t *dma,
                            xhci_device_dma_t *device, uint8_t slot,
                            int in, uint16_t length, uint16_t *received)
{
    xhci_bulk_transfer_t transfer;
    if (!received || xhci_bulk_prepare(device, in, length, &transfer) != 0)
        return -1;
    uint8_t dci = in ? device->bulk_in_dci : device->bulk_out_dci;
    xhci_write32(base, caps->doorbell_offset + (uint32_t)slot * 4, dci);
    /* BOT uses three sequential bulk TDs. Poll those completions more often
     * without shortening the one-second recovery deadline. */
    for (uint32_t elapsed_us = 0;
         elapsed_us < XHCI_COMMAND_TIMEOUT_MS * 1000u;
         elapsed_us += XHCI_BULK_POLL_US) {
        uint32_t status = xhci_read32(base,
                                      caps->cap_length + XHCI_OP_USBSTS);
        if (status & (XHCI_STS_HSE | XHCI_STS_HCE | XHCI_STS_HALTED))
            break;
        xhci_trb_t event;
        int ready = xhci_poll_event(base, caps, dma, &event);
        if (ready < 0) break;
        if (ready) {
            if (((event.control >> 10) & 0x3fu) ==
                XHCI_TRB_TYPE_TRANSFER_EVENT) {
                int completion = xhci_bulk_event(device, slot, &event,
                                                  &transfer);
                if (completion == XHCI_BULK_STALL) {
                    if (in) clflush_range(device->data, length);
                    *received = transfer.actual;
                    return completion;
                }
                if (completion != 0) return completion;
                if (transfer.complete) {
                    if (in) clflush_range(device->data, length);
                    *received = transfer.actual;
                    return 0;
                }
            }
        }
        hpet_udelay(XHCI_BULK_POLL_US);
    }
    return -1;
}

static int xhci_bot_command(volatile uint8_t *base,
                             const xhci_caps_t *caps,
                             xhci_dma_state_t *dma,
                             xhci_device_dma_t *device,
                             uint8_t slot, uint32_t tag,
                             const uint8_t *cdb, uint8_t cdb_length,
                             uint8_t *buffer, uint16_t length, int data_in)
{
    uint8_t cbw[USB_BOT_CBW_LENGTH];
    if ((length && !buffer) || length > XHCI_BULK_DATA_BYTES ||
        usb_bot_make_cbw(cbw, tag, length, 0, data_in,
                         cdb, cdb_length) != 0)
        return -3;
    device->bot_data_actual = 0;
    memcpy(device->data, cbw, sizeof(cbw));
    uint16_t received = 0;
    int cbw_status = xhci_probe_bulk(base, caps, dma, device, slot, 0,
                                     sizeof(cbw), &received);
    if (cbw_status == XHCI_BULK_STALL) return XHCI_BULK_STALL;
    if (cbw_status != 0 ||
        received != sizeof(cbw))
        return -3;
    uint16_t data_bytes = 0;
    if (length) {
        if (!data_in) memcpy(device->data, buffer, length);
        int data_status = xhci_probe_bulk(base, caps, dma, device, slot,
                                          data_in, length, &received);
        if (data_status != 0 && data_status != XHCI_BULK_STALL)
            return -3;
        data_bytes = received;
        device->bot_data_actual = data_bytes;
        /* EP0 recovery shares device->data, so preserve any Data-In bytes now. */
        if (data_in) memcpy(buffer, device->data, received);
        if (data_status == XHCI_BULK_STALL) return XHCI_BOT_DATA_STALL;
    }
    int csw_status = xhci_probe_bulk(base, caps, dma, device, slot, 1,
                                     USB_BOT_CSW_LENGTH, &received);
    if (csw_status == XHCI_BULK_STALL) return XHCI_BOT_CSW_STALL;
    if (csw_status != 0)
        return -3;
    int status = usb_bot_check_csw(cbw, device->data, received);
    if (status != 0) return status;
    return data_bytes == length ? 0 : USB_BOT_RESET_REQUIRED;
}

typedef struct xhci_bot_control_context {
    volatile uint8_t *base;
    const xhci_caps_t *caps;
    xhci_dma_state_t *dma;
    xhci_device_dma_t *device;
    uint8_t slot;
} xhci_bot_control_context_t;

static int xhci_bot_control(void *context, const uint8_t setup[8])
{
    xhci_bot_control_context_t *request = context;
    xhci_ep0_transfer_t transfer;
    if (!request || !setup || setup[6] || setup[7] ||
        xhci_ep0_prepare_no_data_type(request->device, setup[0], setup[1],
                                       (uint16_t)setup[2] |
                                       ((uint16_t)setup[3] << 8),
                                       (uint16_t)setup[4] |
                                       ((uint16_t)setup[5] << 8),
                                       &transfer) != 0)
        return -1;
    return xhci_wait_ep0(request->base, request->caps, request->dma,
                          request->device, request->slot, &transfer);
}

/* xHCI 1.2b requires clearing the HS Hub's TT after an Address Device
 * USB Transaction Error. The child is not published yet, so use the parent
 * Hub's EP0 directly while io_lock still protects this topology generation. */
static int xhci_clear_tt_after_address_error(xhci_controller_state_t *state,
                                               xhci_port_attachment_t *parent,
                                               xhci_port_attachment_t *child)
{
    if (!state || !parent || !child ||
        parent->controller != state || child->controller != state ||
        child->parent != parent || !parent->hub_active ||
        !parent->slot || parent->slot != child->device.tt_hub_slot ||
        parent->device.speed_id != 3 || !child->device.speed_id ||
        child->device.speed_id > 2 ||
        (parent->hub_protocol != 1 && parent->hub_protocol != 2) ||
        !parent->device.ep0 || !child->downstream_port ||
        child->downstream_port > parent->hub.ports ||
        child->device.tt_port != child->downstream_port)
        return -1;
    uint8_t setup[8];
    if (usb_hub_clear_tt_address_setup(setup, parent->hub_protocol,
                                       child->downstream_port) != 0)
        return -1;
    xhci_bot_control_context_t request = {
        .base = state->mmio, .caps = &state->caps, .dma = &state->dma,
        .device = &parent->device, .slot = parent->slot,
    };
    return xhci_bot_control(&request, setup);
}

/* The parent Hub's EP0 is a different Slot, but shares the controller event
 * ring. io_lock keeps the parent and child generations stable here. */
static int xhci_clear_child_tt_bulk(void *context, uint8_t dci)
{
    xhci_port_attachment_t *child = context;
    if (!child || !child->controller || !child->parent || !child->slot)
        return -1;
    xhci_port_attachment_t *parent = child->parent;
    xhci_controller_state_t *state = child->controller;
    if (!parent->hub_active || !parent->slot ||
        parent->slot != child->device.tt_hub_slot ||
        parent->device.speed_id != 3 ||
        (parent->hub_protocol != 1 && parent->hub_protocol != 2) ||
        !child->downstream_port ||
        child->downstream_port > parent->hub.ports ||
        child->downstream_port > USB_HUB_MAX_PORTS ||
        parent->children[child->downstream_port] != child ||
        !child->device.output || !parent->device.ep0)
        return -1;
    uint8_t endpoint = dci == child->device.bulk_in_dci ?
        child->bot.bulk_in : dci == child->device.bulk_out_dci ?
        child->bot.bulk_out : 0;
    clflush_range(child->device.output, state->caps.context_bytes);
    uint8_t address = child->device.output[3] & 0xffu;
    uint8_t setup[8];
    if (usb_hub_clear_tt_bulk_setup(setup, parent->hub_protocol,
                                    child->downstream_port, address,
                                    endpoint) != 0)
        return -1;
    xhci_bot_control_context_t request = {
        .base = state->mmio, .caps = &state->caps, .dma = &state->dma,
        .device = &parent->device, .slot = parent->slot,
    };
    return xhci_bot_control(&request, setup);
}

static int xhci_bot_clear_tt_if_needed(xhci_device_dma_t *device,
                                        uint8_t dci)
{
    if (!device->tt_hub_slot) return 0;
    return device->clear_tt_bulk ?
        device->clear_tt_bulk(device->tt_clear_context, dci) : -1;
}

/* Reset Endpoint alone would retry the failed packet. Move the xHC to the
 * producer's next TRB only after the device-side HALT has been cleared. */
static int xhci_skip_stalled_bulk(volatile uint8_t *base,
                                   const xhci_caps_t *caps,
                                   xhci_dma_state_t *dma,
                                   xhci_device_dma_t *device,
                                   uint8_t slot, uint8_t dci)
{
    int in = dci == device->bulk_in_dci;
    uint64_t ring = in ? device->bulk_in_physical :
                         device->bulk_out_physical;
    unsigned direction = !!in;
    uint64_t next = (ring +
                     (uint64_t)device->bulk_enqueue[direction] * 16) |
                    device->bulk_cycle[direction];
    xhci_trb_t set_dequeue = {
        .parameter = next,
        .control = (XHCI_TRB_TYPE_SET_TR_DEQUEUE_POINTER << 10) |
                   ((uint32_t)dci << 16) | ((uint32_t)slot << 24),
    };
    uint8_t returned_slot = 0;
    if (!ring || device->bulk_enqueue[direction] >= 255 ||
        device->bulk_cycle[direction] > 1 ||
        xhci_execute_command(base, caps, dma, &set_dequeue,
                              &returned_slot) != 0 || returned_slot != slot)
        return -1;
    uint32_t *ep = device->output +
                   (unsigned)dci * caps->context_bytes / sizeof(uint32_t);
    clflush_range(ep, caps->context_bytes);
    uint64_t observed = (uint64_t)ep[2] | ((uint64_t)ep[3] << 32);
    if ((ep[0] & 7u) != 3 || observed != next) return -1;
    device->bulk_pending = 0;
    device->bulk_pending_dci = 0;
    device->bulk_stalled_dci = 0;
    return 0;
}

static int xhci_bot_recovery_valid(volatile void *mmio,
                                    const xhci_caps_t *caps,
                                    xhci_dma_state_t *dma,
                                    const xhci_device_dma_t *device,
                                    uint8_t slot,
                                    const usb_bot_interface_t *bot)
{
    return mmio && caps && dma && device && bot &&
           slot && slot <= caps->max_slots && bot->configuration &&
           (bot->bulk_in & 0xf0u) == 0x80u &&
           (bot->bulk_out & 0xf0u) == 0 &&
           (bot->bulk_in & 15u) && (bot->bulk_out & 15u) &&
           device->output && device->bulk_in && device->bulk_out &&
           (caps->context_bytes == 32 || caps->context_bytes == 64) &&
           device->bulk_in_dci ==
               (uint8_t)(2 * (bot->bulk_in & 15u) + 1) &&
           device->bulk_out_dci ==
               (uint8_t)(2 * (bot->bulk_out & 15u)) &&
           !device->ep0_pending;
}

int xhci_bot_reset_recovery(volatile void *mmio, const xhci_caps_t *caps,
                            xhci_dma_state_t *dma, xhci_device_dma_t *device,
                            uint8_t slot, const usb_bot_interface_t *bot)
{
    if (!xhci_bot_recovery_valid(mmio, caps, dma, device, slot, bot))
        return -1;
    uint8_t stalled = device->bulk_stalled_dci;
    if (device->bulk_pending != !!stalled ||
        (stalled && (device->bulk_pending_dci != stalled ||
                     (stalled != device->bulk_in_dci &&
                      stalled != device->bulk_out_dci) ||
                     (device->tt_hub_slot && !device->clear_tt_bulk))))
        return -1;
    if (stalled) {
        uint32_t *ep = device->output +
                       (unsigned)stalled * caps->context_bytes /
                       sizeof(uint32_t);
        clflush_range(ep, caps->context_bytes);
        if ((ep[0] & 7u) != 2 ||
            xhci_quiesce_pending_endpoint(mmio, caps, dma, device,
                                           slot, stalled) != 0 ||
            xhci_bot_clear_tt_if_needed(device, stalled) != 0)
            return -1;
    }
    xhci_bot_control_context_t request = {
        .base = mmio, .caps = caps, .dma = dma,
        .device = device, .slot = slot,
    };
    if (usb_bot_reset_recovery(bot->interface_number, bot->bulk_in,
                                bot->bulk_out, xhci_bot_control,
                                &request) != 0)
        return -1;
    return stalled ? xhci_skip_stalled_bulk(mmio, caps, dma, device,
                                            slot, stalled) : 0;
}

static int xhci_bot_finish_csw(volatile void *mmio, const xhci_caps_t *caps,
                                xhci_dma_state_t *dma,
                                xhci_device_dma_t *device, uint8_t slot,
                                const usb_bot_interface_t *bot,
                                uint32_t tag, uint16_t expected_bytes,
                                uint16_t received)
{
    int status = usb_bot_check_csw_fields(tag, expected_bytes,
                                           device->data, received);
    if (status == USB_BOT_RESET_REQUIRED ||
        (status == 0 && device->bot_data_actual != expected_bytes))
        return xhci_bot_reset_recovery(mmio, caps, dma, device, slot, bot) ==
               0 ? 1 : -1;
    return status == 0 ? 0 : 1;
}

int xhci_bot_retry_stalled_csw(volatile void *mmio, const xhci_caps_t *caps,
                                xhci_dma_state_t *dma,
                                xhci_device_dma_t *device, uint8_t slot,
                                const usb_bot_interface_t *bot,
                                uint32_t tag, uint16_t expected_bytes)
{
    if (!xhci_bot_recovery_valid(mmio, caps, dma, device, slot, bot) ||
        !expected_bytes || expected_bytes > XHCI_BULK_DATA_BYTES ||
        (device->tt_hub_slot && !device->clear_tt_bulk) ||
        !device->bulk_pending ||
        device->bulk_pending_dci != device->bulk_in_dci ||
        device->bulk_stalled_dci != device->bulk_in_dci)
        return -1;
    uint32_t *ep = device->output +
                   (unsigned)device->bulk_in_dci * caps->context_bytes /
                   sizeof(uint32_t);
    clflush_range(ep, caps->context_bytes);
    if ((ep[0] & 7u) != 2 ||
        xhci_quiesce_pending_endpoint(mmio, caps, dma, device, slot,
                                      device->bulk_in_dci) != 0 ||
        xhci_bot_clear_tt_if_needed(device, device->bulk_in_dci) != 0)
        return -1;

    xhci_bot_control_context_t request = {
        .base = mmio, .caps = caps, .dma = dma,
        .device = device, .slot = slot,
    };
    uint8_t clear_in[8] = {0x02, 0x01, 0, 0, bot->bulk_in, 0, 0, 0};
    if (xhci_bot_control(&request, clear_in) != 0 ||
        xhci_skip_stalled_bulk(mmio, caps, dma, device, slot,
                                device->bulk_in_dci) != 0)
        return -1;

    uint16_t received = 0;
    int result = xhci_probe_bulk(mmio, caps, dma, device, slot, 1,
                                  USB_BOT_CSW_LENGTH, &received);
    if (result == XHCI_BULK_STALL)
        return xhci_bot_reset_recovery(mmio, caps, dma, device, slot, bot) ==
               0 ? 1 : -1;
    if (result != 0) return -1;
    return xhci_bot_finish_csw(mmio, caps, dma, device, slot, bot, tag,
                                expected_bytes, received);
}

int xhci_bot_finish_stalled_data(volatile void *mmio,
                                  const xhci_caps_t *caps,
                                  xhci_dma_state_t *dma,
                                  xhci_device_dma_t *device, uint8_t slot,
                                  const usb_bot_interface_t *bot,
                                  int data_in, uint32_t tag,
                                  uint16_t expected_bytes)
{
    if (!xhci_bot_recovery_valid(mmio, caps, dma, device, slot, bot) ||
        !expected_bytes || expected_bytes > XHCI_BULK_DATA_BYTES ||
        (data_in != 0 && data_in != 1) ||
        (device->tt_hub_slot && !device->clear_tt_bulk) ||
        device->bot_data_actual > expected_bytes ||
        !device->bulk_pending)
        return -1;
    uint8_t dci = data_in ? device->bulk_in_dci : device->bulk_out_dci;
    if (device->bulk_pending_dci != dci ||
        device->bulk_stalled_dci != dci)
        return -1;
    uint32_t *ep = device->output +
                   (unsigned)dci * caps->context_bytes / sizeof(uint32_t);
    clflush_range(ep, caps->context_bytes);
    if ((ep[0] & 7u) != 2 ||
        xhci_quiesce_pending_endpoint(mmio, caps, dma, device,
                                      slot, dci) != 0 ||
        xhci_bot_clear_tt_if_needed(device, dci) != 0)
        return -1;

    xhci_bot_control_context_t request = {
        .base = mmio, .caps = caps, .dma = dma,
        .device = device, .slot = slot,
    };
    uint8_t clear_data[8] = {
        0x02, 0x01, 0, 0, data_in ? bot->bulk_in : bot->bulk_out, 0, 0, 0,
    };
    if (xhci_bot_control(&request, clear_data) != 0 ||
        xhci_skip_stalled_bulk(mmio, caps, dma, device, slot, dci) != 0)
        return -1;

    /* A data STALL can be an ordinary command failure; CSW decides whether
     * the BOT command completed or needs full Reset Recovery. */
    uint16_t received = 0;
    int result = xhci_probe_bulk(mmio, caps, dma, device, slot, 1,
                                  USB_BOT_CSW_LENGTH, &received);
    if (result == XHCI_BULK_STALL)
        return xhci_bot_retry_stalled_csw(mmio, caps, dma, device, slot,
                                           bot, tag, expected_bytes);
    if (result != 0) return -1;
    return xhci_bot_finish_csw(mmio, caps, dma, device, slot, bot, tag,
                                expected_bytes, received);
}

static int xhci_probe_bot_command_in(volatile uint8_t *base,
                                      const xhci_caps_t *caps,
                                      xhci_dma_state_t *dma,
                                      xhci_device_dma_t *device,
                                      uint8_t slot, uint32_t tag,
                                      const uint8_t *cdb, uint8_t cdb_length,
                                      uint8_t *response, uint16_t length)
{
    return xhci_bot_command(base, caps, dma, device, slot, tag,
                             cdb, cdb_length, response, length, 1);
}

static int xhci_bot_rw_blocks(volatile void *mmio, const xhci_caps_t *caps,
                               xhci_dma_state_t *dma,
                               xhci_device_dma_t *device, uint8_t slot,
                               uint64_t block_count, uint32_t block_size,
                               uint64_t lba, uint8_t sectors, void *buffer,
                               int write, uint32_t tag)
{
    if (!mmio || !caps || !dma || !device || !buffer ||
        !slot || slot > caps->max_slots ||
        !block_size || block_size > 4096 ||
        !sectors || sectors > XHCI_BULK_DATA_BYTES / block_size ||
        lba >= block_count ||
        sectors > block_count - lba ||
        !(device->bulk_in && device->bulk_out && device->data))
        return XHCI_BOT_INVALID_REQUEST;
    uint8_t cdb[16], cdb_length;
    if (usb_scsi_rw_cdb(cdb, &cdb_length, lba, sectors, write) != 0)
        return XHCI_BOT_INVALID_REQUEST;
    return xhci_bot_command(mmio, caps, dma, device, slot, tag,
                             cdb, cdb_length, buffer,
                             (uint16_t)sectors * block_size, !write);
}

int xhci_bot_rw_4k(volatile void *mmio, const xhci_caps_t *caps,
                    xhci_dma_state_t *dma, xhci_device_dma_t *device,
                    uint8_t slot, uint64_t block_count, uint64_t lba,
                    uint8_t sectors, void *buffer, int write, uint32_t tag)
{
    return xhci_bot_rw_blocks(mmio, caps, dma, device, slot, block_count,
                              512, lba, sectors, buffer, write, tag);
}

static int xhci_disk_rw(block_device_t *disk, uint64_t lba,
                         uint32_t count, void *buffer, int write)
{
    if (!disk) return -1;
    if (!count) return 0;
    if (!buffer || lba >= disk->total_blocks ||
        count > disk->total_blocks - lba)
        return -1;
    xhci_port_attachment_t *attached = disk->private_data;
    if (!attached || !attached->block_size || attached->block_size > 4096)
        return -1;
    xhci_controller_state_t *state = attached->controller;
    mutex_lock(&state->io_lock);
    if (__atomic_load_n(&attached->failed, __ATOMIC_ACQUIRE) ||
        xhci_unrecoverable(state) || !state->mmio || !attached->slot) {
        mutex_unlock(&state->io_lock);
        return -1;
    }
    uint8_t *bytes = buffer;
    uint32_t done = 0;
    int result = 0;
    while (done < count) {
        uint8_t max_blocks = XHCI_BULK_DATA_BYTES / attached->block_size;
        uint8_t chunk = count - done > max_blocks ?
                        max_blocks : count - done;
        uint16_t bytes_this_command = chunk * attached->block_size;
        uint32_t tag = attached->next_tag++;
        result = xhci_bot_rw_blocks(state->mmio, &state->caps, &state->dma,
                                 &attached->device, attached->slot,
                                 attached->block_count, attached->block_size,
                                 lba + done, chunk,
                                 bytes + (size_t)done * attached->block_size,
                                 write, tag);
        /* A valid CSW with Command Failed completes this BOT transaction.
         * Report the I/O error, but keep the Slot available for later I/O. */
        if (result == USB_BOT_COMMAND_FAILED) break;
        if (result == XHCI_BOT_CSW_STALL && !xhci_unrecoverable(state)) {
            int retry = xhci_bot_retry_stalled_csw(state->mmio,
                        &state->caps, &state->dma, &attached->device,
                        attached->slot, &attached->bot, tag,
                        bytes_this_command);
            if (retry == 0) {
                result = 0;
                done += chunk;
                continue;
            }
            if (retry == 1) break;
        }
        if (result == XHCI_BOT_DATA_STALL && !xhci_unrecoverable(state)) {
            int recovered = xhci_bot_finish_stalled_data(state->mmio,
                              &state->caps, &state->dma, &attached->device,
                              attached->slot, &attached->bot, !write,
                              tag, bytes_this_command);
            if (recovered == 0) {
                result = 0;
                done += chunk;
                continue;
            }
            if (recovered == 1) break;
        }
        if ((result == USB_BOT_RESET_REQUIRED ||
             result == XHCI_BULK_STALL) &&
            !xhci_unrecoverable(state) &&
            xhci_bot_reset_recovery(state->mmio, &state->caps, &state->dma,
                                    &attached->device, attached->slot,
                                    &attached->bot) == 0)
            break;
        if (result != 0) {
            wb_printf("[ xHCI ] %s LBA %lu transport error %d; slot offline\n",
                      disk->name, (unsigned long)(lba + done), result);
            __atomic_store_n(&attached->failed, 1, __ATOMIC_RELEASE);
            block_disk_quiesce(disk);
            /* Keep the shared event ring safe for another Slot before this
             * callback releases the controller lock. An unowned event has
             * already invalidated the ring; do not issue more commands. */
            int halted = !!(xhci_read32(state->mmio,
                              state->caps.cap_length + XHCI_OP_USBSTS) &
                              XHCI_STS_HALTED);
            int closed = -2;
            if (!xhci_unrecoverable(state) || halted)
                closed = xhci_close_slot(state->mmio, &state->caps,
                                          &state->dma, xhci_pages(state),
                                          &attached->device,
                                          attached->slot);
            if (closed != -2) attached->slot = 0;
            if (closed != 0) xhci_mark_unrecoverable(state);
            break;
        }
        done += chunk;
    }
    mutex_unlock(&state->io_lock);
    return result == 0 ? 0 : -1;
}

static int xhci_disk_read(block_device_t *disk, uint64_t lba,
                           uint32_t count, void *buffer)
{
    return xhci_disk_rw(disk, lba, count, buffer, 0);
}

static int xhci_disk_write(block_device_t *disk, uint64_t lba,
                            uint32_t count, const void *buffer)
{
    return xhci_disk_rw(disk, lba, count, (void *)buffer, 1);
}

/* Probe runs while the controller I/O lock is held, before disk publication. */
static int xhci_cache_command(void *context, const uint8_t *cdb,
                               uint8_t cdb_length, void *data,
                               uint16_t data_length, int data_in)
{
    xhci_port_attachment_t *attached = context;
    xhci_controller_state_t *state = attached->controller;
    return xhci_bot_command(state->mmio, &state->caps, &state->dma,
                            &attached->device, attached->slot,
                            attached->next_tag++, cdb, cdb_length,
                            data, data_length, data_in);
}

static int xhci_disk_flush(block_device_t *disk)
{
    xhci_port_attachment_t *attached = disk->private_data;
    if (!attached) return -1;
    if (attached->cache_policy == USB_SCSI_CACHE_WRITE_THROUGH ||
        attached->cache_policy == USB_SCSI_CACHE_WCE_DISABLED)
        return 0;
    if (attached->cache_policy != USB_SCSI_CACHE_FLUSH10 &&
        attached->cache_policy != USB_SCSI_CACHE_FLUSH16)
        return -1;
    xhci_controller_state_t *state = attached->controller;
    mutex_lock(&state->io_lock);
    if (__atomic_load_n(&attached->failed, __ATOMIC_ACQUIRE) ||
        xhci_unrecoverable(state) || !state->mmio || !attached->slot) {
        mutex_unlock(&state->io_lock);
        return -1;
    }
    uint8_t cdb[16] = {0};
    uint8_t cdb_length = attached->cache_policy == USB_SCSI_CACHE_FLUSH16 ? 16 : 10;
    cdb[0] = cdb_length == 16 ? 0x91 : 0x35; /* IMMED=0 */
    int result = xhci_bot_command(state->mmio, &state->caps, &state->dma,
                                   &attached->device, attached->slot,
                                   attached->next_tag++, cdb, cdb_length,
                                   NULL, 0, 0);
    if (result != 0) {
        wb_printf("[ xHCI  ] SYNCHRONIZE CACHE failed for %s: BOT result %d\n",
                  disk->name, result);
        if (result == USB_BOT_COMMAND_FAILED) {
            uint8_t sense_cdb[6] = {0x03, 0, 0, 0, 18, 0};
            uint8_t sense[18] = {0};
            int sense_result = xhci_bot_command(state->mmio, &state->caps,
                              &state->dma, &attached->device, attached->slot,
                              attached->next_tag++, sense_cdb,
                              sizeof(sense_cdb), sense, sizeof(sense), 1);
            if (sense_result == 0)
                wb_printf("[ xHCI  ] sense response %#x key %#x ASC %#x ASCQ %#x\n",
                          sense[0] & 0x7fu, sense[2] & 0x0fu,
                          sense[12], sense[13]);
            else
                wb_printf("[ xHCI  ] REQUEST SENSE failed: BOT result %d\n",
                          sense_result);
        }
    }
    if (result != 0 && result != USB_BOT_COMMAND_FAILED) {
        if ((result == USB_BOT_RESET_REQUIRED ||
             result == XHCI_BULK_STALL || result == XHCI_BOT_CSW_STALL) &&
            !xhci_unrecoverable(state) &&
            xhci_bot_reset_recovery(state->mmio, &state->caps, &state->dma,
                                    &attached->device, attached->slot,
                                    &attached->bot) == 0) {
            /* The command failed; recovery only makes later I/O possible. */
        } else {
            __atomic_store_n(&attached->failed, 1, __ATOMIC_RELEASE);
            block_disk_quiesce(disk);
            int halted = !!(xhci_read32(state->mmio,
                              state->caps.cap_length + XHCI_OP_USBSTS) &
                              XHCI_STS_HALTED);
            int closed = -2;
            if (!xhci_unrecoverable(state) || halted)
                closed = xhci_close_slot(state->mmio, &state->caps,
                                          &state->dma, xhci_pages(state),
                                          &attached->device, attached->slot);
            if (closed != -2) attached->slot = 0;
            if (closed != 0) xhci_mark_unrecoverable(state);
        }
    }
    mutex_unlock(&state->io_lock);
    return result == 0 ? 0 : -1;
}

static int xhci_register_disk(xhci_port_attachment_t *attached)
{
    block_device_t *disk = kmalloc(sizeof(real_device_t));
    if (!disk) return -1;
    memset(disk, 0, sizeof(real_device_t));
    disk->type = BLOCK_DISK;
    disk->removable_usb = 1;
    disk->bus = BLOCK_BUS_USB;
    disk->pci_address = attached->controller->pci_address;
    disk->controller_port = attached->port;
    disk->vendor_id = attached->vendor_id;
    disk->product_id = attached->product_id;
    switch (attached->device.speed_id) {
    case 1: disk->usb_speed_kbps = 1500; break;
    case 2: disk->usb_speed_kbps = 12000; break;
    case 3: disk->usb_speed_kbps = 480000; break;
    case 4: disk->usb_speed_kbps = 5000000; break;
    }
    disk->private_data = attached;
    disk->block_size = attached->block_size;
    disk->total_blocks = attached->block_count;
    disk->read = xhci_disk_read;
    disk->write = attached->cache_policy == USB_SCSI_CACHE_UNSAFE ?
                  NULL : xhci_disk_write;
    disk->flush = xhci_disk_flush;
    wb_printf("[ xHCI  ] USB cache policy: %s\n",
              usb_scsi_cache_policy_name(attached->cache_policy));
    attached->disk = disk;
    if (block_register(disk, false) != 0) {
        attached->disk = NULL;
        kfree(disk);
        return -1;
    }
    return 0;
}

/* The topology worker owns each port generation. Quiesce closes its block
 * admission gate before waiting for the controller-wide I/O lock. */
static int xhci_detach_disk_ex(xhci_controller_state_t *state,
                               xhci_port_attachment_t *attached,
                               bool *dma_stopped)
{
    block_device_t *disk = attached->disk;
    if (dma_stopped) *dma_stopped = false;
    if (!disk) return 0;
    if (block_disk_quiesce(disk) != 0) return -1;
    __atomic_store_n(&attached->failed, 1, __ATOMIC_RELEASE);

    mutex_lock(&state->io_lock);
    if (attached->slot) {
        int halted = !!(xhci_read32(state->mmio,
                                     state->caps.cap_length + XHCI_OP_USBSTS) &
                        XHCI_STS_HALTED);
        int closed = -2;
        if (!xhci_unrecoverable(state) || halted)
            closed = xhci_close_slot(state->mmio, &state->caps,
                                         &state->dma, xhci_pages(state),
                                         &attached->device, attached->slot);
        if (closed == -2)
            xhci_mark_unrecoverable(state); /* DMA ownership remains with xHC. */
        else
            attached->slot = 0;
        if (closed != 0)
            xhci_mark_unrecoverable(state);
    }
    mutex_unlock(&state->io_lock);

    while (block_disk_finish_offline(disk) != 0)
        sys_yield();
    disk->private_data = NULL;
    if (block_disk_unpublish(disk) != 0) return -1;
    attached->disk = NULL;
    if (dma_stopped)
        *dma_stopped = !attached->slot ||
            !!(xhci_read32(state->mmio,
                            state->caps.cap_length + XHCI_OP_USBSTS) &
               XHCI_STS_HALTED);
    if (attached->parent) {
        xhci_port_attachment_t *parent = attached->parent;
        wb_printf("[ xHCI  ] hub slot %d port %d disk offline%s\n",
                  parent->slot, attached->downstream_port,
                  attached->slot ? ", DMA retained" : "");
        parent->children[attached->downstream_port] = NULL;
        attached->parent = NULL;
        if (attached->slot) {
            mutex_lock(&state->io_lock);
            attached->next_orphan = state->child_orphans;
            state->child_orphans = attached;
            mutex_unlock(&state->io_lock);
        } else {
            kfree(attached);
        }
    } else {
        wb_printf("[ xHCI  ] root port %d disk offline%s\n",
                  attached->port,
                  attached->slot ? ", DMA retained" : "");
        if (!attached->slot) {
            state->attached[attached->port] = NULL;
            kfree(attached);
        }
    }
    return 0;
}

static int xhci_detach_disk(xhci_controller_state_t *state,
                             xhci_port_attachment_t *attached)
{
    return xhci_detach_disk_ex(state, attached, NULL);
}

/* Called with io_lock: unlink a child generation before its parent Hub Slot
 * can be disabled. An unconfirmed hardware stop moves it to the controller's
 * orphan list, whose pages are reclaimed only after HCHalted. */
static int xhci_detach_hub_child_locked(xhci_controller_state_t *state,
                                        xhci_port_attachment_t *parent,
                                        uint8_t port)
{
    xhci_port_attachment_t *child = parent->children[port];
    if (!child) return 0;
    if (child->disk) return -1; /* Block offline must precede Slot close. */
    uint8_t slot = child->slot;
    int halted = !!(xhci_read32(state->mmio,
                                 state->caps.cap_length + XHCI_OP_USBSTS) &
                    XHCI_STS_HALTED);
    int closed = -2;
    if (!xhci_unrecoverable(state) || halted)
        closed = xhci_close_slot(state->mmio, &state->caps,
                                 &state->dma, xhci_pages(state),
                                 &child->device, slot);
    parent->children[port] = NULL;
    child->parent = NULL;
    if (closed == -2) {
        child->next_orphan = state->child_orphans;
        state->child_orphans = child;
    } else {
        kfree(child);
    }
    if (closed != 0) xhci_mark_unrecoverable(state);
    wb_printf("[ xHCI  ] hub slot %d port %d child slot %d detached%s\n",
              parent->slot, port, slot,
              closed == -2 ? ", DMA retained" : "");
    return closed;
}

/* A Hub owns no block node, but its Slot still needs the same DMA barrier. */
static void xhci_detach_hub(xhci_controller_state_t *state,
                            xhci_port_attachment_t *attached)
{
    for (uint8_t port = 1; port <= attached->hub.ports; port++) {
        xhci_port_attachment_t *child = attached->children[port];
        if (child && child->disk && xhci_detach_disk(state, child) != 0)
            return;
    }
    mutex_lock(&state->io_lock);
    for (uint8_t port = 1; port <= attached->hub.ports; port++) {
        xhci_detach_hub_child_locked(state, attached, port);
        if (attached->children[port]) {
            mutex_unlock(&state->io_lock);
            return; /* A child disk still owns its block object. */
        }
    }
    if (attached->slot) {
        int halted = !!(xhci_read32(state->mmio,
                                     state->caps.cap_length + XHCI_OP_USBSTS) &
                        XHCI_STS_HALTED);
        int closed = -2;
        if (!xhci_unrecoverable(state) || halted)
            closed = xhci_close_slot(state->mmio, &state->caps,
                                         &state->dma, xhci_pages(state),
                                         &attached->device, attached->slot);
        if (closed != -2) attached->slot = 0;
        if (closed != 0) xhci_mark_unrecoverable(state);
    }
    attached->hub_active = 0;
    mutex_unlock(&state->io_lock);
    wb_printf("[ xHCI  ] root port %d hub detached%s\n",
              attached->port, attached->slot ? ", DMA retained" : "");
    if (!attached->slot) {
        state->attached[attached->port] = NULL;
        kfree(attached);
    }
}

/* A failed halt keeps unpublished generations reachable. Once HCHalted is
 * observed, no Slot can DMA, so release those orphan pages exactly once. */
static void xhci_reap_halted_orphans(xhci_controller_state_t *state)
{
    if (!xhci_unrecoverable(state) || !state->mmio) return;
    uint8_t reaped_ports[256];
    unsigned reaped = 0;
    mutex_lock(&state->io_lock);
    if (!(xhci_read32(state->mmio,
                      state->caps.cap_length + XHCI_OP_USBSTS) &
          XHCI_STS_HALTED)) {
        mutex_unlock(&state->io_lock);
        return;
    }
    while (state->child_orphans) {
        xhci_port_attachment_t *child = state->child_orphans;
        state->child_orphans = child->next_orphan;
        if (state->dma.dcbaa && child->slot) {
            state->dma.dcbaa[child->slot] = 0;
            clflush_range(&state->dma.dcbaa[child->slot],
                           sizeof(state->dma.dcbaa[child->slot]));
        }
        xhci_device_release_halted(xhci_pages(state), &child->device);
        kfree(child);
    }
    for (unsigned port = 1; port <= state->caps.max_ports; port++) {
        xhci_port_attachment_t *attached = state->attached[port];
        if (!attached || attached->disk || attached->hub_active) continue;
        if (state->dma.dcbaa) {
            for (unsigned slot = 1; slot <= state->caps.max_slots; slot++) {
                if (slot != attached->slot &&
                    (!attached->device.output_physical ||
                     state->dma.dcbaa[slot] !=
                         attached->device.output_physical))
                    continue;
                state->dma.dcbaa[slot] = 0;
                clflush_range(&state->dma.dcbaa[slot],
                               sizeof(state->dma.dcbaa[slot]));
            }
        }
        xhci_device_release_halted(xhci_pages(state), &attached->device);
        state->attached[port] = NULL;
        kfree(attached);
        reaped_ports[reaped++] = port;
    }
    mutex_unlock(&state->io_lock);
    for (unsigned i = 0; i < reaped; i++)
        wb_printf("[ xHCI  ] root port %d orphan Slot DMA reclaimed after HCHalted\n",
                  reaped_ports[i]);
}

/* The topology thread owns the list. Request a halt even when Slot ownership
 * failed before close could do so. No block callback can retain state once
 * every disk is unpublished, and HCHalted is the controller DMA barrier. */
static int xhci_retire_failed_controller(xhci_controller_state_t **link)
{
    xhci_controller_state_t *state = *link;
    if (!xhci_unrecoverable(state) || !state->mmio) return 0;
    mutex_lock(&state->io_lock);
    if (!(xhci_read32(state->mmio,
                      state->caps.cap_length + XHCI_OP_USBSTS) &
          XHCI_STS_HALTED)) {
        uint32_t command = xhci_read32(state->mmio,
                                        state->caps.cap_length +
                                        XHCI_OP_USBCMD);
        if (command & XHCI_CMD_RUN)
            xhci_write32(state->mmio,
                         state->caps.cap_length + XHCI_OP_USBCMD,
                         command & ~XHCI_CMD_RUN);
        mutex_unlock(&state->io_lock);
        return 0;
    }
    if (state->child_orphans) {
        mutex_unlock(&state->io_lock);
        return 0;
    }
    for (unsigned port = 1; port <= state->caps.max_ports; port++)
        if (state->attached[port]) {
            mutex_unlock(&state->io_lock);
            return 0;
        }
    uint32_t config = MAKE_PCIE_ADDR_1(state->pci_address, 0,
                                       STATUS_COMMAND);
    uint32_t command = read_pcie(config);
    if (command & PCI_CMD_BUS_MASTER) {
        write_pcie(config, (command & 0xffffu) & ~PCI_CMD_BUS_MASTER);
        if (read_pcie(config) & PCI_CMD_BUS_MASTER) {
            mutex_unlock(&state->io_lock);
            return 0;
        }
    }
    mutex_unlock(&state->io_lock);

    *link = state->next;
    if (state->counted) xhci_controller_count--;
    xhci_dma_release_halted(xhci_pages(state), &state->dma);
    io_unmap((uintptr_t)state->mmio, state->mapped_bytes);
    kfree(state);
    wb_printf("[ xHCI  ] failed controller retired after HCHalted\n");
    return 1;
}

static int xhci_probe_bot_inquiry(volatile uint8_t *base,
                                   const xhci_caps_t *caps,
                                   xhci_dma_state_t *dma,
                                   xhci_device_dma_t *device,
                                   uint8_t slot);
static int xhci_probe_capacity_command(volatile uint8_t *base,
                                       const xhci_caps_t *caps,
                                       xhci_dma_state_t *dma,
                                       xhci_device_dma_t *device,
                                       uint8_t slot, uint32_t *tag,
                                       const uint8_t *cdb, uint8_t cdb_length,
                                       uint8_t *response, uint16_t length)
{
    const uint8_t sense_cdb[6] = {0x03, 0, 0, 0, 18, 0};
    for (int attempt = 0; attempt < 5; attempt++) {
        int status = xhci_probe_bot_command_in(base, caps, dma, device,
                                                slot, (*tag)++, cdb,
                                                cdb_length, response, length);
        if (status == 0) return 0;
        if (status != USB_BOT_COMMAND_FAILED) return -1;
        uint8_t sense[18];
        if (xhci_probe_bot_command_in(base, caps, dma, device, slot,
                                      (*tag)++, sense_cdb, sizeof(sense_cdb),
                                      sense, sizeof(sense)) != 0 ||
            !usb_scsi_sense_retryable(sense) || attempt == 4)
            return -1;
        mdelay(100);
    }
    return -1;
}

static int xhci_probe_bot_capacity(volatile uint8_t *base,
                                    const xhci_caps_t *caps,
                                    xhci_dma_state_t *dma,
                                    xhci_device_dma_t *device,
                                    uint8_t slot, uint64_t *block_count,
                                    uint32_t *block_size);

/* Caller holds io_lock. Publish a configured child only after BOT capacity;
 * the parent Hub then owns this generation until child or parent detach. */
static int xhci_probe_hub_child(xhci_controller_state_t *state,
                                 xhci_port_attachment_t *parent,
                                 uint8_t port)
{
    if (!parent->hub_active || !parent->slot || !port || port > 15 ||
        parent->children[port])
        return 1;
    uint16_t status, change;
    if (xhci_hub_port_status(state->mmio, &state->caps, &state->dma,
                             &parent->device, parent->slot, port,
                             &status, &change) != 0)
        return -1;
    if ((status & (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
                   USB_HUB_PORT_POWER)) !=
            (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
             USB_HUB_PORT_POWER) ||
        (change & USB_HUB_PORT_CONNECTION))
        return 1;
    uint8_t speed = (status & USB_HUB_PORT_HIGH_SPEED) ? 3 :
                    (status & USB_HUB_PORT_LOW_SPEED) ? 2 : 1;
    if ((status & (USB_HUB_PORT_HIGH_SPEED | USB_HUB_PORT_LOW_SPEED)) ==
        (USB_HUB_PORT_HIGH_SPEED | USB_HUB_PORT_LOW_SPEED))
        return 1;

    xhci_port_attachment_t *child = kmalloc(sizeof(*child));
    if (!child) return 1;
    *child = (xhci_port_attachment_t){
        .controller = state, .parent = parent, .port = parent->port,
        .downstream_port = port,
    };
    xhci_trb_t enable = {
        .control = (XHCI_TRB_TYPE_ENABLE_SLOT << 10) |
                   ((uint32_t)state->ports[parent->port].slot_type << 16),
    };
    uint8_t slot = 0;
    if (xhci_execute_command(state->mmio, &state->caps, &state->dma,
                              &enable, &slot) != 0 ||
        !slot || slot > state->caps.max_slots) {
        xhci_mark_unrecoverable(state);
        kfree(child);
        return -1;
    }
    child->slot = slot;
    if (xhci_device_alloc_root(&state->caps, xhci_pages(state),
                                parent->port, slot, speed,
                                &child->device) != 0) {
        xhci_trb_t disable = {
            .control = (XHCI_TRB_TYPE_DISABLE_SLOT << 10) |
                       ((uint32_t)slot << 24),
        };
        uint8_t returned = 0;
        int closed = xhci_execute_command(state->mmio, &state->caps,
                                           &state->dma, &disable,
                                           &returned) == 0 &&
                     returned == slot;
        if (!closed) xhci_mark_unrecoverable(state);
        kfree(child);
        return closed ? 1 : -1;
    }
    state->dma.dcbaa[slot] = child->device.output_physical;
    clflush_range(&state->dma.dcbaa[slot], sizeof(state->dma.dcbaa[slot]));
    uint16_t vendor = 0, product = 0, config_bytes = 0;
    int described = 0;
    int tt_clear_failed = 0;
    if (xhci_device_route_usb2_child(&state->caps, &child->device,
                                      parent->slot, parent->device.speed_id,
                                      port) == 0) {
        xhci_trb_t address = {
            .parameter = child->device.input_physical,
            .control = (XHCI_TRB_TYPE_ADDRESS_DEVICE << 10) |
                       ((uint32_t)slot << 24),
        };
        uint8_t returned = 0;
        uint8_t completion = 0;
        int command_done = xhci_execute_command_completion(
            state->mmio, &state->caps, &state->dma, &address,
            &returned, &completion);
        if (command_done == 0 && returned == slot &&
            completion == XHCI_COMPLETION_USB_TRANSACTION_ERROR &&
            child->device.tt_hub_slot &&
            xhci_clear_tt_after_address_error(state, parent, child) != 0)
            tt_clear_failed = 1;
        if (command_done == 0 && returned == slot &&
            completion == XHCI_COMPLETION_SUCCESS) {
            clflush_range(child->device.output, state->caps.context_bytes);
            uint16_t received = 0;
            uint16_t packet = speed == 3 ? 64 : 8;
            if ((child->device.output[3] >> 27) == 2 &&
                (child->device.output[3] & 0xffu) != 0 &&
                xhci_device_alloc_data(&state->caps, xhci_pages(state),
                                        &child->device) == 0 &&
                (speed == 3 ||
                 xhci_read_usb2_ep0_packet(state->mmio, &state->caps,
                                            &state->dma, &child->device,
                                            slot, speed, &packet) == 0) &&
                xhci_get_descriptor(state->mmio, &state->caps, &state->dma,
                                     &child->device, slot, 0x0100, 18,
                                     &received) == 0 && received == 18 &&
                usb_device_descriptor_valid(child->device.data, received,
                                             packet) == 0) {
                vendor = (uint16_t)child->device.data[8] |
                         ((uint16_t)child->device.data[9] << 8);
                product = (uint16_t)child->device.data[10] |
                          ((uint16_t)child->device.data[11] << 8);
                if (xhci_get_descriptor(state->mmio, &state->caps,
                                         &state->dma, &child->device, slot,
                                         0x0200, 9, &received) == 0 &&
                    received == 9 &&
                    usb_config_total_length(child->device.data, received,
                                             &config_bytes) == 0)
                    described = 1;
            }
        }
    }
    usb_bot_interface_t bot = {0};
    int ready = 0;
    if (described) {
        uint16_t received = 0;
        if (xhci_get_descriptor(state->mmio, &state->caps, &state->dma,
                                 &child->device, slot, 0x0200,
                                 config_bytes, &received) == 0 &&
            received == config_bytes &&
            usb_find_bot_interface(child->device.data, received, &bot) == 0 &&
            xhci_device_prepare_bot(&state->caps, xhci_pages(state),
                                     &child->device, parent->port, &bot) == 0) {
            xhci_trb_t configure = {
                .parameter = child->device.input_physical,
                .control = (XHCI_TRB_TYPE_CONFIGURE_ENDPOINT << 10) |
                           ((uint32_t)slot << 24),
            };
            uint8_t returned = 0;
            if (xhci_execute_command(state->mmio, &state->caps,
                                      &state->dma, &configure,
                                      &returned) == 0 && returned == slot) {
                clflush_range(child->device.output,
                               state->caps.context_bytes);
                if ((child->device.output[3] >> 27) == 3 &&
                    xhci_set_configuration(state->mmio, &state->caps,
                                            &state->dma, &child->device,
                                            slot, bot.configuration) == 0 &&
                    xhci_probe_bot_inquiry(state->mmio, &state->caps,
                                            &state->dma, &child->device,
                                            slot) == 0 &&
                    xhci_probe_bot_capacity(state->mmio, &state->caps,
                                             &state->dma, &child->device,
                                             slot, &child->block_count,
                                             &child->block_size) == 0 &&
                    child->block_count)
                    ready = 1;
            }
        }
    }
    if (ready) {
        child->vendor_id = vendor;
        child->product_id = product;
        child->bot = bot;
        child->next_tag = 0x10000;
        child->cache_policy = usb_scsi_probe_cache(xhci_cache_command, child);
        parent->children[port] = child;
        if (child->device.tt_hub_slot) {
            child->device.clear_tt_bulk = xhci_clear_child_tt_bulk;
            child->device.tt_clear_context = child;
        }
        wb_printf("[ xHCI  ] hub slot %d port %d child slot %d device %x:%x BOT %d IN %#x OUT %#x blocks %lu, Slot retained\n",
                  parent->slot, port, slot, vendor, product,
                  bot.configuration, bot.bulk_in, bot.bulk_out,
                  child->block_count);
        return 0;
    }
    int closed = xhci_close_slot(state->mmio, &state->caps, &state->dma,
                                 xhci_pages(state), &child->device, slot);
    if (closed == -2) {
        child->parent = NULL;
        child->next_orphan = state->child_orphans;
        state->child_orphans = child;
    } else {
        kfree(child);
    }
    if (closed != 0) {
        xhci_mark_unrecoverable(state);
        return -1;
    }
    wb_printf("[ xHCI  ] hub slot %d port %d child unbound, Disable Slot completed\n",
              parent->slot, port);
    return tt_clear_failed ? -1 : 1;
}

/* A port keeps one generation until its disk or Hub Slot is retired. */
static void xhci_probe_new_device(xhci_controller_state_t *state,
                                 unsigned port, int initial, bool runtime)
{
    uint8_t major = state->ports[port].major;
    if ((major != 3 && major != 2) || state->attached[port] ||
        state->root_parked[port]) return;
    uint32_t status;
    if (xhci_read_root_port(state->mmio, state->mapped_bytes,
                            &state->caps, state->ports,
                            port, &status) != 0 ||
        (!initial && !(status & XHCI_PORT_CSC)))
        return;
    if ((major == 3 &&
         ((status & (XHCI_PORT_CCS | XHCI_PORT_PED)) !=
              (XHCI_PORT_CCS | XHCI_PORT_PED) ||
          ((status & XHCI_PORT_SPEED_MASK) >> 10) != 4)) ||
        (major == 2 && !(status & XHCI_PORT_CCS))) {
        xhci_clear_root_csc(state->mmio, &state->caps, port);
        return;
    }
    xhci_port_attachment_t *attached = kmalloc(sizeof(*attached));
    if (!attached) return; /* retain CSC and retry */
    *attached = (xhci_port_attachment_t){.controller = state, .port = port};
    xhci_clear_root_csc(state->mmio, &state->caps, port);
    xhci_probe_result_t probe = {0};
    mutex_lock(&state->io_lock);
    int result = xhci_open_root_port(state->mmio, state->mapped_bytes,
                                    &state->caps, state->ports, port,
                                    &state->dma, xhci_pages(state),
                                    &attached->device, &probe);
    if (result == 0 || result == 2) {
        uint32_t current;
        if (probe.port != port ||
            xhci_read_root_port(state->mmio, state->mapped_bytes,
                                &state->caps, state->ports,
                                probe.port, &current) != 0 ||
            (current & (XHCI_PORT_CSC | XHCI_PORT_CCS |
                        XHCI_PORT_PED)) !=
                (XHCI_PORT_CCS | XHCI_PORT_PED)) {
            result = 1;
        } else {
            attached->slot = probe.slot;
            attached->vendor_id = probe.vendor;
            attached->product_id = probe.product;
            if (result == 2) {
                attached->hub_active = 1;
                attached->hub_interface = probe.hub_interface;
                attached->hub = probe.hub;
                attached->hub_protocol = probe.hub_protocol;
                uint16_t bitmap_bytes = (probe.hub.ports + 1 + 7) / 8;
                if (xhci_hub_interrupt_prepare(&attached->device,
                        bitmap_bytes, &attached->hub_interrupt) == 0) {
                    state->attached[port] = attached;
                    xhci_write32(state->mmio, state->caps.doorbell_offset +
                                 (uint32_t)probe.slot * 4,
                                 attached->device.interrupt_in_dci);
                    for (uint8_t child_port = 1;
                         child_port <= attached->hub.ports &&
                         !xhci_unrecoverable(state); child_port++)
                        if (xhci_probe_hub_child(state, attached,
                                                  child_port) < 0) {
                            attached->failed = 1;
                            break;
                        }
                    mutex_unlock(&state->io_lock);
                    wb_printf("[ xHCI  ] root port %d slot %d USB2 hub with %d ports, Slot retained\n",
                              port, probe.slot, probe.hub.ports);
                    return;
                }
                attached->hub_active = 0;
                result = -1;
            } else {
                attached->bot = probe.bot;
                attached->block_count = probe.block_count;
                attached->block_size = probe.block_size;
                attached->next_tag = 0x10000;
                attached->cache_policy = usb_scsi_probe_cache(xhci_cache_command,
                                                                attached);
                state->attached[port] = attached;
                mutex_unlock(&state->io_lock);
                if (xhci_register_disk(attached) == 0) {
                    if (runtime)
                        mbr_scan(attached->disk, false);
                    if (initial)
                        wb_printf("[ xHCI  ] root port %d slot %d %x:%x config %d bytes BOT %d IN %#x OUT %#x INQUIRY %d blocks %lu, Slot retained\n",
                                  probe.port, probe.slot, probe.vendor,
                                  probe.product, probe.config_bytes,
                                  probe.bot.configuration, probe.bot.bulk_in,
                                  probe.bot.bulk_out, probe.inquiry_ok,
                                  probe.block_count);
                    wb_printf("[ xHCI  ] root port %d slot %d disk attached as %s\n",
                              port, probe.slot, attached->disk->name);
                    return;
                }
                mutex_lock(&state->io_lock);
                result = -1;
            }
        }
        int closed = xhci_close_slot(state->mmio, &state->caps,
                                          &state->dma, xhci_pages(state),
                                          &attached->device, probe.slot);
        attached->slot = closed == -2 ? probe.slot : 0;
        if (closed != 0) xhci_mark_unrecoverable(state);
    } else if (result < 0) {
        xhci_mark_unrecoverable(state);
    }
    mutex_unlock(&state->io_lock);
    if (initial && result == 1 && probe.slot && !xhci_unrecoverable(state))
        wb_printf("[ xHCI  ] root port %d slot %d %x:%x config %d bytes unbound, Disable Slot completed\n",
                  probe.port, probe.slot, probe.vendor, probe.product,
                  probe.config_bytes);
    if (xhci_unrecoverable(state))
        wb_printf("[ xHCI  ] root port %d enumeration failed; controller retained\n",
                  port);
    if (attached->slot || attached->device.output)
        state->attached[port] = attached; /* halt unconfirmed: retain DMA */
    else {
        state->attached[port] = NULL;
        kfree(attached);
    }
}

/* Process a completed status bitmap before rearming its receive page. */
static int xhci_hub_process_changes(xhci_controller_state_t *state,
                                     xhci_port_attachment_t *attached)
{
    if (!attached->hub_interrupt.complete ||
        attached->device.interrupt_pending)
        return 0;
    uint8_t bitmap[USB_HUB_BITMAP_BYTES];
    memcpy(bitmap, attached->hub_changes, sizeof(bitmap));
    memset(attached->hub_changes, 0, sizeof(attached->hub_changes));
    if (bitmap[0] & 1u) {
        uint16_t status, change;
        if (xhci_hub_status(state->mmio, &state->caps, &state->dma,
                            &attached->device, attached->slot,
                            &status, &change) != 0 ||
            ((status | change) & ~(USB_HUB_STATUS_LOCAL_POWER |
                                   USB_HUB_STATUS_OVER_CURRENT)))
            return -1;
        if ((change & USB_HUB_STATUS_LOCAL_POWER) &&
            xhci_hub_clear_change(state->mmio, &state->caps, &state->dma,
                                   &attached->device, attached->slot,
                                   USB_HUB_FEAT_C_HUB_LOCAL_POWER) != 0)
            return -1;
        if ((change & USB_HUB_STATUS_OVER_CURRENT) &&
            xhci_hub_clear_change(state->mmio, &state->caps, &state->dma,
                                   &attached->device, attached->slot,
                                   USB_HUB_FEAT_C_HUB_OVER_CURRENT) != 0)
            return -1;
        wb_printf("[ xHCI  ] hub slot %d status %#x change %#x\n",
                  attached->slot, status, change);
        if (status & (USB_HUB_STATUS_LOCAL_POWER |
                      USB_HUB_STATUS_OVER_CURRENT))
            return -1; /* Child power is not proven; detach the subtree. */
        /* Power may have returned without individual port change bits. */
        for (unsigned port = 1; port <= attached->hub.ports; port++)
            bitmap[port / 8] |= 1u << (port % 8);
    }
    for (unsigned port = 1; port <= attached->hub.ports; port++) {
        if (!(bitmap[port / 8] & (1u << (port % 8)))) continue;
        uint16_t status, change;
        if (xhci_hub_port_status(state->mmio, &state->caps, &state->dma,
                                 &attached->device, attached->slot, port,
                                 &status, &change) != 0)
            return -1;
        wb_printf("[ xHCI  ] hub slot %d port %d change status %#x bits %#x\n",
                  attached->slot, port, status, change);
        if (xhci_hub_ack_changes(state->mmio, &state->caps, &state->dma,
                                  &attached->device, attached->slot, port,
                                  change) != 0)
            return -1;
        if (!(status & USB_HUB_PORT_CONNECTION))
            attached->hub_parked[port] = 0;
        if (attached->children[port] &&
            ((change & USB_HUB_PORT_CONNECTION) ||
             (status & (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
                        USB_HUB_PORT_POWER)) !=
                 (USB_HUB_PORT_CONNECTION | USB_HUB_PORT_ENABLE |
                  USB_HUB_PORT_POWER) ||
             (status & USB_HUB_PORT_OVER_CURRENT))) {
            if (attached->children[port]->disk) {
                attached->children[port]->failed = 1;
                continue; /* Block offline must run outside io_lock. */
            }
            if (xhci_detach_hub_child_locked(state, attached, port) != 0)
                return -1;
        }
        /* The change is acknowledged; a user scan inspects empty ports. */
    }
    uint16_t bytes = (attached->hub.ports + 1 + 7) / 8;
    if (xhci_hub_interrupt_prepare(&attached->device, bytes,
                                    &attached->hub_interrupt) != 0)
        return -1;
    xhci_write32(state->mmio, state->caps.doorbell_offset +
                 (uint32_t)attached->slot * 4,
                 attached->device.interrupt_in_dci);
    return 0;
}

static void xhci_poll_idle_events(xhci_controller_state_t *state)
{
    if (xhci_unrecoverable(state)) return;
    mutex_lock(&state->io_lock);
    for (unsigned i = 0; i < XHCI_EVENT_TRBS; i++) {
        xhci_trb_t event;
        int ready = xhci_poll_event(state->mmio, &state->caps,
                                     &state->dma, &event);
        if (!ready) break;
        if (ready < 0 ||
            ((event.control >> 10) & 0x3fu) !=
                XHCI_TRB_TYPE_PORT_STATUS_CHANGE) {
            xhci_mark_unrecoverable(state);
            break;
        }
    }
    mutex_unlock(&state->io_lock);
}

/* The topology worker owns parent/child links. Block operations may wait for
 * io_lock, so admission and publication happen outside that lock. */
static void xhci_hub_maintain_children(xhci_controller_state_t *state,
                                        xhci_port_attachment_t *parent,
                                        bool allow_attach)
{
    for (uint8_t port = 1; port <= parent->hub.ports; port++) {
        xhci_port_attachment_t *child = parent->children[port];
        if (child && child->disk &&
            __atomic_load_n(&child->failed, __ATOMIC_ACQUIRE)) {
            if (xhci_detach_disk(state, child) != 0) return;
            child = parent->children[port];
        }
        if (child && !child->disk && child->failed) {
            mutex_lock(&state->io_lock);
            xhci_detach_hub_child_locked(state, parent, port);
            mutex_unlock(&state->io_lock);
            child = parent->children[port];
        }
        if (child && !child->disk && child->slot && child->block_count &&
            !xhci_unrecoverable(state)) {
            if (xhci_register_disk(child) == 0) {
                mbr_scan(child->disk, false);
                wb_printf("[ xHCI  ] hub slot %d port %d child slot %d disk attached as %s\n",
                          parent->slot, port, child->slot,
                          child->disk->name);
            } else
                child->failed = 1;
        }
        if (!parent->children[port] && parent->hub_parked[port] &&
            hpet_time_ns() >=
                parent->hub_park_retry_after[port] &&
            !xhci_unrecoverable(state)) {
            mutex_lock(&state->io_lock);
            uint16_t status, change;
            if (xhci_hub_port_status(state->mmio, &state->caps, &state->dma,
                                     &parent->device, parent->slot, port,
                                     &status, &change) == 0 &&
                !(status & USB_HUB_PORT_CONNECTION))
                parent->hub_parked[port] = 0;
            parent->hub_park_retry_after[port] =
                hpet_time_ns() + 1000000000ULL;
            mutex_unlock(&state->io_lock);
        }
        if (!parent->children[port] && !parent->hub_parked[port] &&
            allow_attach &&
            !xhci_unrecoverable(state)) {
            mutex_lock(&state->io_lock);
            uint16_t status, change;
            int result = xhci_hub_port_status(state->mmio, &state->caps,
                                                &state->dma, &parent->device,
                                                parent->slot, port,
                                                &status, &change);
            if (result == 0 && (status & USB_HUB_PORT_CONNECTION)) {
                result = xhci_hub_ack_changes(state->mmio, &state->caps,
                                                &state->dma, &parent->device,
                                                parent->slot, port,
                                                change);
                if (result == 0)
                    result = xhci_hub_reset_port(state->mmio, &state->caps,
                                                   &state->dma,
                                                   &parent->device,
                                                   parent->slot, port);
                if (result == 0)
                    result = xhci_probe_hub_child(state, parent, port) < 0 ?
                             -1 : 0;
            }
            if (result != 0) parent->failed = 1;
            mutex_unlock(&state->io_lock);
            if (result != 0) return;
        }
    }
}

static enum usb_unplug_result xhci_unplug_attachment(
    xhci_controller_state_t *state, xhci_port_attachment_t *attached,
    uint8_t *parked)
{
    block_device_t *disk = attached->disk;
    if (xhci_unrecoverable(state) &&
        !(xhci_read32(state->mmio,
                       state->caps.cap_length + XHCI_OP_USBSTS) &
          XHCI_STS_HALTED))
        return USB_UNPLUG_FAILED;
    block_get(disk);
    if (block_disk_prepare_unplug(disk) != 0) {
        block_put(disk);
        return USB_UNPLUG_BUSY;
    }
    if (block_disk_flush_quiesced(disk) != 0) {
        /* Keep the disk published so sync can retry a failed writeback. */
        if (!__atomic_load_n(&attached->failed, __ATOMIC_ACQUIRE) &&
            !xhci_unrecoverable(state))
            (void)block_disk_cancel_unplug(disk);
        block_put(disk);
        return USB_UNPLUG_FAILED;
    }
    *parked = 1;
    bool dma_stopped = false;
    int detached = xhci_detach_disk_ex(state, attached, &dma_stopped);
    block_put(disk);
    return detached == 0 && dma_stopped ?
        USB_UNPLUG_SAFE : USB_UNPLUG_FAILED;
}

static enum usb_unplug_result xhci_manual_unplug(uint64_t disk_id)
{
    for (xhci_controller_state_t *state = xhci_controllers; state;
         state = state->next) {
        if (!state->mmio) continue;
        for (unsigned port = 1; port <= state->caps.max_ports; port++) {
            xhci_port_attachment_t *root = state->attached[port];
            if (!root) continue;
            if (root->disk && root->disk->id == disk_id)
                return xhci_unplug_attachment(
                    state, root, &state->root_parked[port]);
            if (!root->hub_active) continue;
            for (uint8_t child_port = 1;
                 child_port <= root->hub.ports; child_port++) {
                xhci_port_attachment_t *child = root->children[child_port];
                if (child && child->disk && child->disk->id == disk_id)
                    return xhci_unplug_attachment(
                        state, child, &root->hub_parked[child_port]);
            }
        }
    }
    return USB_UNPLUG_NOT_FOUND;
}

void xhci_topology_thread(void)
{
    uint64_t scanned = 0;
    uint64_t unplug_seen = 0;
    while (1) {
        uint64_t unplug = usb_unplug_generation();
        if (unplug != unplug_seen) {
            enum usb_unplug_result result =
                xhci_manual_unplug(usb_unplug_disk_id());
            usb_unplug_finished(USB_SCAN_XHCI, unplug, result);
            unplug_seen = unplug;
        }
        uint64_t requested = usb_scan_generation(USB_SCAN_XHCI);
        bool allow_attach = requested != scanned;
        for (xhci_controller_state_t **link = &xhci_controllers;
             *link;) {
            xhci_controller_state_t *state = *link;
            if (!state->mmio) {
                link = &state->next;
                continue;
            }
            xhci_poll_idle_events(state);
            for (unsigned port = 1; port <= state->caps.max_ports; port++) {
                xhci_port_attachment_t *attached = state->attached[port];
                if (!attached && state->root_parked[port] &&
                    !xhci_unrecoverable(state)) {
                    uint32_t empty_status;
                    if (xhci_read_root_port(state->mmio, state->mapped_bytes,
                                            &state->caps, state->ports,
                                            port, &empty_status) == 0 &&
                        !(empty_status & XHCI_PORT_CCS))
                        state->root_parked[port] = 0;
                }
                if (!attached || (!attached->disk && !attached->hub_active))
                    continue;
                uint32_t status = 0;
                if (!xhci_unrecoverable(state) &&
                    xhci_read_root_port(state->mmio, state->mapped_bytes,
                                        &state->caps, state->ports,
                                        port, &status) != 0)
                    continue;
                if (xhci_unrecoverable(state) ||
                    __atomic_load_n(&attached->failed, __ATOMIC_ACQUIRE) ||
                    (status & XHCI_PORT_CSC) ||
                    (status & (XHCI_PORT_CCS | XHCI_PORT_PED)) !=
                        (XHCI_PORT_CCS | XHCI_PORT_PED)) {
                    if (attached->disk)
                        xhci_detach_disk(state, attached);
                    else
                        xhci_detach_hub(state, attached);
                    continue;
                } else if (attached->hub_active &&
                           attached->hub_interrupt.complete) {
                    mutex_lock(&state->io_lock);
                    int handled = xhci_hub_process_changes(state, attached);
                    if (handled != 0) attached->failed = 1;
                    mutex_unlock(&state->io_lock);
                    if (handled != 0) {
                        xhci_detach_hub(state, attached);
                        continue;
                    }
                }
                if (attached->hub_active)
                    xhci_hub_maintain_children(state, attached, allow_attach);
            }
            xhci_reap_halted_orphans(state);
            if (xhci_retire_failed_controller(link)) continue;
            if (allow_attach && !xhci_unrecoverable(state))
                for (unsigned port = 1; port <= state->caps.max_ports; port++) {
                    if (xhci_unrecoverable(state)) break;
                    xhci_probe_new_device(state, port, 1, true);
                }
            /* Hub child probing creates a Slot under io_lock. Publish its
             * block device outside that lock before acknowledging scan. */
            if (allow_attach && !xhci_unrecoverable(state))
                for (unsigned port = 1; port <= state->caps.max_ports; port++) {
                    xhci_port_attachment_t *attached = state->attached[port];
                    if (attached && attached->hub_active)
                        xhci_hub_maintain_children(state, attached, false);
                }
            link = &state->next;
        }
        if (allow_attach) {
            scanned = requested;
            usb_scan_finished(USB_SCAN_XHCI, scanned);
        }
        (void)sys_sleep_ms(allow_attach ? 10 : 250);
    }
}

static int xhci_probe_bot_inquiry(volatile uint8_t *base,
                                   const xhci_caps_t *caps,
                                   xhci_dma_state_t *dma,
                                   xhci_device_dma_t *device,
                                   uint8_t slot)
{
    const uint8_t cdb[6] = {0x12, 0, 0, 0, 36, 0};
    uint8_t response[36];
    if (xhci_probe_bot_command_in(base, caps, dma, device, slot, 1,
                                   cdb, sizeof(cdb), response,
                                   sizeof(response)) != 0 ||
        (response[0] & 0x1fu) != 0 || response[4] < 31)
        return -1;
    return 0;
}

static int xhci_probe_bot_capacity(volatile uint8_t *base,
                                    const xhci_caps_t *caps,
                                    xhci_dma_state_t *dma,
                                    xhci_device_dma_t *device,
                                    uint8_t slot, uint64_t *block_count,
                                    uint32_t *block_size)
{
    if (!block_count || !block_size) return -1;
    const uint8_t capacity_cdb[10] = {0x25};
    uint32_t tag = 2;
    uint8_t capacity10[8];
    uint64_t count;
    uint32_t size;
    if (xhci_probe_capacity_command(base, caps, dma, device, slot, &tag,
                                     capacity_cdb, sizeof(capacity_cdb),
                                     capacity10, sizeof(capacity10)) != 0)
        return -1;
    if (capacity10[0] == 0xff && capacity10[1] == 0xff &&
        capacity10[2] == 0xff && capacity10[3] == 0xff) {
        const uint8_t cdb16[16] = {0x9e, 0x10, 0, 0, 0, 0, 0, 0,
                                   0, 0, 0, 0, 0, 32};
        uint8_t capacity16[32];
        if (xhci_probe_capacity_command(base, caps, dma, device, slot, &tag,
                                         cdb16, sizeof(cdb16), capacity16,
                                         sizeof(capacity16)) != 0 ||
            usb_scsi_capacity16(capacity16, &count, &size) != 0 ||
            count <= UINT32_MAX)
            return -1;
    } else {
        uint32_t blocks;
        if (usb_scsi_capacity10(capacity10, &blocks, &size) != 0)
            return -1;
        count = blocks;
    }
    if (size != 512 && size != 4096) return -1;
    *block_count = count;
    *block_size = size;
    return 0;
}

int xhci_probe_command_ring(volatile void *mmio, size_t mapped_bytes,
                            const xhci_caps_t *caps, xhci_dma_state_t *dma)
{
    if (!mmio || !caps || !dma || !dma->command_ring.trbs ||
        !dma->event_ring.trbs ||
        (size_t)caps->cap_length + XHCI_OP_USBSTS + 4 > mapped_bytes ||
        (uint64_t)caps->runtime_offset + XHCI_RT_ERDP + 8 > mapped_bytes ||
        (uint64_t)caps->doorbell_offset + 4 > mapped_bytes)
        return -1;
    volatile uint8_t *base = mmio;
    uint32_t op = caps->cap_length;
    if (!(xhci_read32(base, op + XHCI_OP_USBSTS) & XHCI_STS_HALTED))
        return -1;

    uint32_t cmd = xhci_read32(base, op + XHCI_OP_USBCMD);
    xhci_write32(base, op + XHCI_OP_USBCMD, cmd | XHCI_CMD_RUN);
    int result = -1;
    if (xhci_wait_halted(base, op, 0) != 0) goto stop;

    xhci_trb_t noop = {.control = XHCI_TRB_TYPE_NOOP_COMMAND << 10};
    uint8_t slot_id = 0;
    result = xhci_execute_command(base, caps, dma, &noop, &slot_id);

stop:
    xhci_write32(base, op + XHCI_OP_USBCMD,
                 xhci_read32(base, op + XHCI_OP_USBCMD) & ~XHCI_CMD_RUN);
    if (xhci_wait_halted(base, op, 1) != 0)
        return -2; /* DMA pages must remain owned by this controller. */
    return result;
}

static int xhci_scan_slot(volatile void *mmio, size_t mapped_bytes,
                           const xhci_caps_t *caps,
                           const xhci_port_protocol_t ports[256],
                           uint8_t requested_port,
                           xhci_dma_state_t *dma,
                           const xhci_dma_pages_t *pages,
                           xhci_device_dma_t *device,
                           xhci_probe_result_t *probe, int keep_slot)
{
    if (!mmio || !caps || !ports || !dma || !dma->dcbaa ||
        !pages || !device || device->output || device->input ||
        device->ep0 || device->data ||
        !probe || requested_port > caps->max_ports ||
        !dma->command_ring.trbs || !dma->event_ring.trbs ||
        (size_t)caps->cap_length + XHCI_OP_USBSTS + 4 > mapped_bytes ||
        (uint64_t)caps->runtime_offset + XHCI_RT_ERDP + 8 > mapped_bytes ||
        (uint64_t)caps->doorbell_offset +
            ((uint64_t)caps->max_slots + 1) * 4 > mapped_bytes)
        return -1;
    volatile uint8_t *base = mmio;
    uint8_t chosen = 0;
    unsigned first = requested_port ? requested_port : 1;
    unsigned last = requested_port ? requested_port : caps->max_ports;
    for (unsigned candidate = first; candidate <= last; candidate++) {
        if (ports[candidate].major != 3 && ports[candidate].major != 2)
            continue;
        uint32_t portsc;
        if (xhci_read_root_port(mmio, mapped_bytes, caps, ports,
                                candidate, &portsc) != 0)
            return -1;
        if ((ports[candidate].major == 3 &&
             (portsc & (XHCI_PORT_CCS | XHCI_PORT_PED)) ==
                 (XHCI_PORT_CCS | XHCI_PORT_PED) &&
             ((portsc & XHCI_PORT_SPEED_MASK) >> 10) == 4) ||
            (ports[candidate].major == 2 && (portsc & XHCI_PORT_CCS))) {
            chosen = candidate;
            break;
        }
    }
    if (!chosen) return 1;
    uint32_t port_offset = caps->cap_length + XHCI_OP_PORT_BASE +
                           (uint32_t)(chosen - 1) * XHCI_OP_PORT_STRIDE;
    if (ports[chosen].major == 3)
        wb_printf("[ xHCI  ] USB3 port %d before enumeration PORTSC %#x\n",
                  chosen, xhci_read32(base, port_offset));
    uint32_t op = caps->cap_length;
    const char *phase = "controller status";
    uint32_t status = xhci_read32(base, op + XHCI_OP_USBSTS);
    if (status & (XHCI_STS_HSE | XHCI_STS_HCE)) return -1;
    if (status & XHCI_STS_HALTED) {
        uint32_t cmd = xhci_read32(base, op + XHCI_OP_USBCMD);
        xhci_write32(base, op + XHCI_OP_USBCMD, cmd | XHCI_CMD_RUN);
    }
    int result = -1;
    uint8_t slot_id = 0;
    phase = "controller start";
    if (xhci_wait_halted(base, op, 0) != 0) goto stop_slot_probe;

    uint8_t speed = 4;
    if (ports[chosen].major == 3) {
        phase = "USB3 port ready";
        if (xhci_wait_usb3_root_port(base, port_offset, chosen) != 0)
            goto stop_slot_probe;
    } else {
        phase = "USB2 port reset";
        if (xhci_reset_usb2_root_port(mmio, mapped_bytes, caps,
                                      ports, chosen, &speed) != 0) {
            uint32_t current = xhci_read32(base, port_offset);
            if (!(current & XHCI_PORT_CCS) ||
                (current & XHCI_PORT_CSC)) {
                wb_printf("[ xHCI  ] port %u changed during reset; "
                          "will retry on scan (PORTSC %#x)\n",
                          chosen, current);
                result = 1; /* No Slot exists yet; controller can continue. */
            }
            goto stop_slot_probe;
        }
        /* USB 2.0 reset recovery precedes the first address-zero transfer.
         * PRC only says the reset finished, not that the device is ready. */
        hpet_udelay(10000);
    }

    xhci_trb_t enable = {
        .control = (XHCI_TRB_TYPE_ENABLE_SLOT << 10) |
                   ((uint32_t)ports[chosen].slot_type << 16),
    };
    phase = "Enable Slot";
    if (xhci_execute_command(base, caps, dma, &enable, &slot_id) != 0 ||
        !slot_id || slot_id > caps->max_slots)
        goto stop_slot_probe;
    int addressed = 0;
    int recoverable_address_error = 0;
    int described = 0;
    int configured = 0;
    int hub_ready = 0;
    int hub_seen = 0;
    xhci_probe_result_t found = {.port = chosen, .slot = slot_id};
    phase = "root device allocation";
    if (xhci_device_alloc_root(caps, pages, chosen, slot_id,
                               speed, device) == 0) {
        dma->dcbaa[slot_id] = device->output_physical;
        clflush_range(&dma->dcbaa[slot_id], sizeof(dma->dcbaa[slot_id]));
        xhci_trb_t address = {
            .parameter = device->input_physical,
            .control = (XHCI_TRB_TYPE_ADDRESS_DEVICE << 10) |
                       ((uint32_t)slot_id << 24),
        };
        uint8_t returned_slot = 0;
        uint8_t address_code = 0;
        if (speed == 4)
            wb_printf("[ xHCI  ] USB3 port %d before Address Device PORTSC %#x\n",
                      chosen, xhci_read32(base, port_offset));
        phase = "Address Device";
        int address_ret = xhci_execute_command_completion(base, caps, dma,
                                  &address, &returned_slot, &address_code);
        recoverable_address_error = address_ret == 0 &&
            returned_slot == slot_id &&
            address_code == XHCI_COMPLETION_USB_TRANSACTION_ERROR;
        if (address_ret == 0 && address_code == XHCI_COMPLETION_SUCCESS &&
            returned_slot == slot_id) {
            clflush_range(device->output, caps->context_bytes);
            addressed = (device->output[3] >> 27) == 2 &&
                        (device->output[3] & 0xffu) != 0;
            uint16_t received = 0;
            uint16_t config_bytes = 0;
            uint16_t ep0_packet = speed == 4 ? 9 :
                                  speed == 3 ? 64 : 8;
            phase = "device descriptor";
            if (addressed &&
                xhci_device_alloc_data(caps, pages, device) == 0 &&
                (speed >= 3 ||
                 xhci_read_usb2_ep0_packet(base, caps, dma, device,
                                           slot_id, speed,
                                           &ep0_packet) == 0) &&
                xhci_get_descriptor(base, caps, dma, device, slot_id,
                                    0x0100, 18, &received) == 0 &&
                received == 18 && device->data[0] == 18 &&
                device->data[1] == 1 &&
                device->data[7] == ep0_packet &&
                device->data[17] != 0) {
                found.vendor = (uint16_t)device->data[8] |
                               ((uint16_t)device->data[9] << 8);
                found.product = (uint16_t)device->data[10] |
                                ((uint16_t)device->data[11] << 8);
                int high_speed_hub = speed == 3 ?
                    usb_high_speed_hub_protocol(device->data, 18) : -1;
                int usb2_hub = device->data[4] == 9 &&
                               device->data[5] == 0 &&
                               ((speed == 1 && device->data[6] == 0) ||
                                high_speed_hub > 0);
                if (high_speed_hub > 0)
                    found.hub_protocol = high_speed_hub;
                if (speed <= 2)
                    wb_printf("[ xHCI  ] root port %d speed-id %d EP0 %d bytes device %x:%x\n",
                              chosen, speed, ep0_packet,
                              found.vendor, found.product);
                phase = "configuration descriptor";
                if (xhci_get_descriptor(base, caps, dma, device, slot_id,
                                        0x0200, 9, &received) == 0 &&
                    received == 9 &&
                    usb_config_total_length(device->data, 9,
                                             &config_bytes) == 0 &&
                    xhci_get_descriptor(base, caps, dma, device, slot_id,
                                        0x0200, config_bytes,
                                        &received) == 0 &&
                    received == config_bytes) {
                    int matched = usb_find_bot_interface(device->data,
                                                           config_bytes,
                                                           &found.bot);
                    if (matched == 0 || matched == -2) {
                        found.config_bytes = config_bytes;
                        described = 1;
                        phase = "endpoint configuration";
                        if (matched == 0 &&
                            xhci_device_prepare_bot(caps, pages, device,
                                                     chosen, &found.bot) == 0) {
                            xhci_trb_t configure = {
                                .parameter = device->input_physical,
                                .control =
                                    (XHCI_TRB_TYPE_CONFIGURE_ENDPOINT << 10) |
                                    ((uint32_t)slot_id << 24),
                            };
                            uint8_t configured_slot = 0;
                            if (xhci_execute_command(base, caps, dma,
                                                      &configure,
                                                      &configured_slot) == 0 &&
                                configured_slot == slot_id) {
                                clflush_range(device->output,
                                               caps->context_bytes);
                                uint32_t slot_state = device->output[3] >> 27;
                                if (slot_state == 3 &&
                                    xhci_set_configuration(base, caps, dma,
                                                            device, slot_id,
                                                            found.bot.configuration) == 0) {
                                    configured = 1;
                                    phase = "BOT inquiry/capacity";
                                    found.inquiry_ok =
                                        xhci_probe_bot_inquiry(base, caps,
                                                               dma, device,
                                                               slot_id) == 0;
                                    if (found.inquiry_ok)
                                        xhci_probe_bot_capacity(base, caps,
                                                                dma, device,
                                                                slot_id,
                                                                &found.block_count,
                                                                &found.block_size);
                                }
                            }
                        } else if (matched == -2 && usb2_hub) {
                            hub_seen = 1;
                            usb_hub_interface_t hub_if;
                            uint16_t hub_bytes = 0;
                            usb_hub_descriptor_t hub;
                            if (usb_find_hub_interface(device->data,
                                                        config_bytes,
                                                        &hub_if) == 0 &&
                                xhci_control_in(base, caps, dma, device,
                                                 slot_id, 0xa0,
                                                 USB_HUB_REQ_GET_DESCRIPTOR,
                                                 USB_HUB_DESC_TYPE << 8, 0,
                                                 7 + 2 * USB_HUB_BITMAP_BYTES,
                                                 &hub_bytes) == 0 &&
                                usb_parse_hub_descriptor(device->data,
                                                          hub_bytes,
                                                          &hub) == 0) {
                                wb_printf("[ xHCI  ] root port %d slot %d USB2 hub descriptor: %d ports, power-good %d ms\n",
                                          chosen, slot_id, hub.ports,
                                          hub.power_good_2ms * 2);
                                if (xhci_device_prepare_usb2_hub(caps, pages,
                                        device, chosen, &hub_if, &hub) == 0) {
                                    xhci_trb_t configure = {
                                        .parameter = device->input_physical,
                                        .control =
                                            (XHCI_TRB_TYPE_CONFIGURE_ENDPOINT << 10) |
                                            ((uint32_t)slot_id << 24),
                                    };
                                    uint8_t configured_slot = 0;
                                    if (xhci_execute_command(base, caps, dma,
                                            &configure, &configured_slot) == 0 &&
                                        configured_slot == slot_id) {
                                        uint32_t *output_slot = device->output;
                                        uint32_t *output_ep = device->output +
                                            (unsigned)device->interrupt_in_dci *
                                            caps->context_bytes / sizeof(uint32_t);
                                        clflush_range(output_slot,
                                                       caps->context_bytes);
                                        clflush_range(output_ep,
                                                       caps->context_bytes);
                                        /* QEMU copies Context Entries but
                                         * omits Hub/Ports in its Output Slot
                                         * Context; verify the command and
                                         * enabled endpoint instead. */
                                        if ((output_slot[3] >> 27) == 3 &&
                                            (output_ep[0] & 7u) == 1 &&
                                            xhci_set_configuration(base, caps,
                                                dma, device, slot_id,
                                                hub_if.configuration) == 0 &&
                                            xhci_hub_power_ports(base, caps,
                                                dma, device, slot_id,
                                                &hub) == 0) {
                                            found.hub_interface = hub_if;
                                            found.hub = hub;
                                            hub_ready = 1;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        } else {
            wb_printf("[ xHCI  ] Address Device ret %d code %u slot %u expected %u input slot %#x EP0 %#x\n",
                      address_ret, address_code, returned_slot, slot_id,
                      device->input[caps->context_bytes / 4],
                      device->input[caps->context_bytes / 2 + 1]);
        }
    }
    int ready = addressed && described && configured &&
                found.inquiry_ok && found.block_count;
    if (keep_slot && ready) {
        *probe = found;
        return 0; /* Caller now owns the running controller and Slot. */
    }
    if (keep_slot && addressed && described && hub_ready) {
        *probe = found;
        return 2; /* Caller owns a configured Hub Slot. */
    }
    xhci_trb_t disable = {
        .control = (XHCI_TRB_TYPE_DISABLE_SLOT << 10) |
                   ((uint32_t)slot_id << 24),
    };
    uint8_t returned_slot = 0;
    if ((!device->output ||
         xhci_quiesce_pending_device(base, caps, dma, device,
                                     slot_id) == 0) &&
        xhci_execute_command(base, caps, dma, &disable,
                              &returned_slot) == 0 &&
        returned_slot == slot_id &&
        (recoverable_address_error ||
         (addressed && described &&
          (!found.bot.configuration || ready) &&
          (!hub_seen || hub_ready)))) {
        *probe = found;
        result = (recoverable_address_error || keep_slot) ? 1 : 0;
    }

    if (keep_slot && result == 1) {
        /* Disable Slot Completion is the DMA barrier for this Slot. Leave
         * RUN set so another root port can be enumerated immediately. */
        if (device->output) {
            dma->dcbaa[slot_id] = 0;
            clflush_range(&dma->dcbaa[slot_id], sizeof(dma->dcbaa[slot_id]));
            xhci_device_release_disabled(pages, device);
        }
        return 1;
    }

stop_slot_probe:
    if (result < 0)
        wb_printf("[ xHCI  ] port %d slot %d probe failed at %s: USBSTS %#x PORTSC %#x\n",
                  chosen, slot_id, phase,
                  xhci_read32(base, op + XHCI_OP_USBSTS),
                  xhci_read32(base, port_offset));
    xhci_write32(base, op + XHCI_OP_USBCMD,
                 xhci_read32(base, op + XHCI_OP_USBCMD) & ~XHCI_CMD_RUN);
    if (xhci_wait_halted(base, op, 1) != 0) return -2;
    if (device->output) {
        dma->dcbaa[slot_id] = 0;
        clflush_range(&dma->dcbaa[slot_id], sizeof(dma->dcbaa[slot_id]));
        xhci_device_release_halted(pages, device);
    }
    return result;
}

int xhci_probe_slot(volatile void *mmio, size_t mapped_bytes,
                    const xhci_caps_t *caps,
                    const xhci_port_protocol_t ports[256],
                    xhci_dma_state_t *dma,
                    const xhci_dma_pages_t *pages,
                    xhci_device_dma_t *device,
                    xhci_probe_result_t *probe)
{
    return xhci_scan_slot(mmio, mapped_bytes, caps, ports, 0,
                           dma, pages, device, probe, 0);
}

int xhci_open_root_slot(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps,
                       const xhci_port_protocol_t ports[256],
                       xhci_dma_state_t *dma,
                       const xhci_dma_pages_t *pages,
                       xhci_device_dma_t *device,
                       xhci_probe_result_t *probe)
{
    return xhci_scan_slot(mmio, mapped_bytes, caps, ports, 0,
                           dma, pages, device, probe, 1);
}

int xhci_open_root_port(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps,
                       const xhci_port_protocol_t ports[256], uint8_t port,
                       xhci_dma_state_t *dma,
                       const xhci_dma_pages_t *pages,
                       xhci_device_dma_t *device,
                       xhci_probe_result_t *probe)
{
    if (!port) return -1;
    return xhci_scan_slot(mmio, mapped_bytes, caps, ports, port,
                           dma, pages, device, probe, 1);
}

int xhci_close_slot(volatile void *mmio, const xhci_caps_t *caps,
                        xhci_dma_state_t *dma,
                        const xhci_dma_pages_t *pages,
                        xhci_device_dma_t *device, uint8_t slot)
{
    if (!mmio || !caps || !dma || !dma->dcbaa || !pages ||
        !device || !device->output || !slot || slot > caps->max_slots ||
        dma->dcbaa[slot] != device->output_physical)
        return -2; /* No DMA barrier was established; retain this Slot. */
    volatile uint8_t *base = mmio;
    uint32_t op = caps->cap_length;
    int halted = !!(xhci_read32(base, op + XHCI_OP_USBSTS) &
                    XHCI_STS_HALTED);
    int result = -1;
    if (!halted) {
        xhci_trb_t disable = {
            .control = (XHCI_TRB_TYPE_DISABLE_SLOT << 10) |
                       ((uint32_t)slot << 24),
        };
        uint8_t returned_slot = 0;
        if (xhci_quiesce_pending_device(base, caps, dma, device, slot) == 0)
            result = xhci_execute_command(base, caps, dma, &disable,
                                           &returned_slot) == 0 &&
                     returned_slot == slot ? 0 : -1;
        if (result == 0) {
            dma->dcbaa[slot] = 0;
            clflush_range(&dma->dcbaa[slot], sizeof(dma->dcbaa[slot]));
            xhci_device_release_disabled(pages, device);
            return 0;
        }
        xhci_write32(base, op + XHCI_OP_USBCMD,
                     xhci_read32(base, op + XHCI_OP_USBCMD) & ~XHCI_CMD_RUN);
    }
    if (xhci_wait_halted(base, op, 1) != 0) return -2;
    dma->dcbaa[slot] = 0;
    clflush_range(&dma->dcbaa[slot], sizeof(dma->dcbaa[slot]));
    xhci_device_release_halted(pages, device);
    return result;
}

/* Claim and configure the HC. A supported disk or Hub retains RUN and MMIO. */
int init_xhci_controller(uint8_t bus, uint8_t dev, uint8_t func)
{
    uint32_t address = MAKE_PCIE_ADDR(bus, dev, func, 0);
    uint32_t bar0 = read_pcie(MAKE_PCIE_ADDR_1(address, 0, BAR0));
    if ((bar0 & 1) || ((bar0 >> 1) & 3) == 1 ||
        ((bar0 >> 1) & 3) == 3)
        return -1;
    uint64_t phys = bar0 & ~0xfu;
    if (((bar0 >> 1) & 3) == 2) {
        uint32_t bar1 = read_pcie(MAKE_PCIE_ADDR_1(address, 0, BAR1));
        phys |= (uint64_t)bar1 << 32;
    }
    if (!phys) return -1;

    uint32_t command = read_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND));
    if (!(command & PCI_CMD_MEM_SPACE))
        write_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND),
                   (command & 0xffffu) | PCI_CMD_MEM_SPACE);
    size_t mapped_bytes = 4096;
    volatile void *mmio = (volatile void *)(uintptr_t)io_remap(phys, mapped_bytes);
    if (!mmio) return -1;
    xhci_caps_t caps;
    const char *stage = "capabilities";
    int ret = xhci_parse_caps(mmio, mapped_bytes, &caps);
    if (ret == 0) {
        stage = "extended capability mapping";
        ret = xhci_map_extended_caps(phys, &mmio, &mapped_bytes);
    }
    if (ret == 0) {
        stage = "BIOS handoff/reset";
        ret = xhci_prepare_controller(mmio, mapped_bytes, &caps);
    }
    if (ret == 0)
        xhci_route_panther_point_ports(address);
    if (ret == 0) {
        stage = "MMIO expansion";
        uint64_t end = caps.runtime_offset + XHCI_RT_ERDP + 8u;
        uint64_t doorbell_end = (uint64_t)caps.doorbell_offset +
                                ((uint64_t)caps.max_slots + 1) * 4;
        if (end < doorbell_end) end = doorbell_end;
        uint64_t port_end = (uint64_t)caps.cap_length +
                            XHCI_OP_PORT_BASE +
                            (uint64_t)caps.max_ports * XHCI_OP_PORT_STRIDE;
        if (end < port_end) end = port_end;
        if (end > XHCI_MMIO_LIMIT_BYTES) ret = -1;
        else if (end > mapped_bytes)
            ret = xhci_map_through(phys, &mmio, &mapped_bytes, end);
    }
    xhci_controller_state_t *state = NULL;
    int unsafe_dma = 0;
    int bus_master_added = 0;
    int retained_state = 0;
    if (ret == 0) {
        stage = "state allocation";
        state = kmalloc(sizeof(*state));
        if (!state) ret = -1;
    }
    if (ret == 0) {
        *state = (xhci_controller_state_t){
            .pci_address = address, .mmio_physical = phys, .mmio = mmio,
            .mapped_bytes = mapped_bytes, .caps = caps,
        };
        mutex_init(&state->io_lock);
        stage = "supported protocols";
        ret = xhci_parse_protocols(mmio, mapped_bytes, &caps,
                                   state->ports);
        if (ret == 0) {
            stage = "DMA allocation";
            ret = xhci_dma_alloc(&caps, xhci_pages(state), &state->dma);
        }
        if (ret == 0) state->dma.event_context = state;
        if (ret == 0) {
            stage = "DCBAA";
            ret = xhci_install_dcbaa(mmio, mapped_bytes, &caps,
                                     state->dma.dcbaa_physical);
        }
        if (ret == 0) {
            stage = "rings";
            ret = xhci_configure_rings(mmio, mapped_bytes, &caps,
                                       &state->dma);
        }
    }
    if (ret == 0) {
        stage = "PCI bus master";
        uint32_t pci_command =
            read_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND));
        if (!(pci_command & PCI_CMD_BUS_MASTER)) {
            write_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND),
                       (pci_command & 0xffffu) | PCI_CMD_BUS_MASTER);
            bus_master_added = 1;
        }
        if (!(read_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND)) &
              PCI_CMD_BUS_MASTER))
            ret = -1;
    }
    if (ret == 0) {
        stage = "command ring";
        ret = xhci_probe_command_ring(mmio, mapped_bytes, &caps,
                                      &state->dma);
        if (ret == -2) unsafe_dma = 1;
    }
    if (ret == 0) {
        /* Consume pre-enumeration attach changes. A later CSC then belongs
         * to this Slot's generation, even if CCS has returned to one. */
        for (unsigned port = 1; port <= caps.max_ports; port++)
            if (state->ports[port].major)
                xhci_clear_root_csc(mmio, &caps, port);
    }
    if (ret == 0) {
        stage = "port enumeration";
        for (unsigned port = 1; port <= caps.max_ports; port++) {
            if (!state->ports[port].major) continue;
            xhci_probe_new_device(state, port, 1, false);
            if (xhci_unrecoverable(state)) {
                ret = -1;
                if (!(xhci_read32(mmio, caps.cap_length + XHCI_OP_USBSTS) &
                      XHCI_STS_HALTED))
                    unsafe_dma = 1;
                break;
            }
        }
    }
    /* The command-ring probe and an unsuccessful port probe leave RUN clear.
     * Keep an otherwise healthy controller running even with no initial
     * device: a halted xHC need not report later port connect changes. */
    if (ret == 0 &&
        (xhci_read32(mmio, caps.cap_length + XHCI_OP_USBSTS) &
         XHCI_STS_HALTED)) {
        stage = "idle controller start";
        uint32_t op = caps.cap_length;
        uint32_t cmd = xhci_read32(mmio, op + XHCI_OP_USBCMD);
        xhci_write32(mmio, op + XHCI_OP_USBCMD, cmd | XHCI_CMD_RUN);
        if (xhci_wait_halted(mmio, op, 0) != 0) {
            ret = -1;
            xhci_write32(mmio, op + XHCI_OP_USBCMD,
                         xhci_read32(mmio, op + XHCI_OP_USBCMD) &
                         ~XHCI_CMD_RUN);
            if (xhci_wait_halted(mmio, op, 1) != 0)
                unsafe_dma = 1;
        }
    }
    if (bus_master_added && !unsafe_dma && ret != 0) {
        uint32_t pci_command =
            read_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND));
        write_pcie(MAKE_PCIE_ADDR_1(address, 0, STATUS_COMMAND),
                   (pci_command & 0xffffu) & ~PCI_CMD_BUS_MASTER);
    }
    if (ret == 0) {
        unsigned usb2_ports = 0, usb3_ports = 0;
        for (unsigned port = 1; port <= caps.max_ports; port++) {
            usb2_ports += state->ports[port].major == 2;
            usb3_ports += state->ports[port].major == 3;
            if (state->ports[port].major) {
                uint32_t portsc;
                if (xhci_read_root_port(mmio, mapped_bytes, &caps,
                                        state->ports, port, &portsc) == 0 &&
                    (portsc & XHCI_PORT_CCS))
                    wb_printf("[ xHCI  ] root port %d USB%d speed-id %d PORTSC %#x\n",
                              port, state->ports[port].major,
                              (portsc & XHCI_PORT_SPEED_MASK) >> 10,
                              portsc);
            }
        }
        state->next = xhci_controllers;
        xhci_controllers = state;
        state->counted = 1;
        xhci_controller_count++;
        int running = !(xhci_read32(mmio, caps.cap_length + XHCI_OP_USBSTS) &
                        XHCI_STS_HALTED);
        wb_printf("[ xHCI  ] %d:%d:%d No Op completed, %s; version %#x slots %d ports %d (USB2 %d USB3 %d) scratchpads %d controllers %d\n",
                  bus, dev, func, running ? "running" : "halted",
                  caps.version, caps.max_slots,
                  caps.max_ports, usb2_ports, usb3_ports,
                  caps.scratchpad_buffers,
                  xhci_controller_count);
    } else {
        if (state) {
            int retained = unsafe_dma;
            for (unsigned port = 1; port <= caps.max_ports; port++)
                retained |= state->attached[port] != NULL;
            if (retained) {
                retained_state = 1;
                xhci_mark_unrecoverable(state);
                state->next = xhci_controllers;
                xhci_controllers = state;
                wb_printf("[ xHCI  ] controller failed; retaining live Slot state\n");
            } else {
                xhci_dma_release_halted(xhci_pages(state), &state->dma);
                kfree(state);
            }
        }
        wb_printf("[ xHCI  ] %d:%d:%d initialization failed at %s\n",
                  bus, dev, func, stage);
    }
    if (ret != 0 && !unsafe_dma && !retained_state) {
        io_unmap((uintptr_t)mmio, mapped_bytes);
    }
    return ret;
}
