#ifndef OS_USB_XHCI_H
#define OS_USB_XHCI_H

#include <stddef.h>
#include <stdint.h>
#include "machine/usb/bot.h"
#include "machine/usb/config.h"

/* xHCI 1.2 §5.3 capability and §5.4 operational register offsets. */
#define XHCI_CAPLENGTH       0x00
#define XHCI_HCSPARAMS1      0x04
#define XHCI_HCSPARAMS2      0x08
#define XHCI_HCCPARAMS1      0x10
#define XHCI_DBOFF           0x14
#define XHCI_RTSOFF          0x18
#define XHCI_OP_PAGESIZE     0x08
#define XHCI_OP_USBCMD       0x00
#define XHCI_OP_USBSTS       0x04
#define XHCI_OP_DCBAAP       0x30
#define XHCI_OP_CRCR         0x18
#define XHCI_OP_CONFIG       0x38
#define XHCI_OP_PORT_BASE    0x400
#define XHCI_OP_PORT_STRIDE  0x10
#define XHCI_PORT_CCS       (1u << 0)
#define XHCI_PORT_PED       (1u << 1)
#define XHCI_PORT_PR        (1u << 4)
#define XHCI_PORT_PLS_MASK  (0xfu << 5)
#define XHCI_PORT_PP        (1u << 9)
#define XHCI_PORT_SPEED_MASK (0xfu << 10)
#define XHCI_PORT_CSC       (1u << 17)
#define XHCI_PORT_PEC       (1u << 18)
#define XHCI_PORT_WRC       (1u << 19)
#define XHCI_PORT_PRC       (1u << 21)
#define XHCI_PORT_WPR       (1u << 31)
/* PORTSC read-only and RWS fields. Excludes reset, strobe and RW1CS bits. */
#define XHCI_PORT_NEUTRAL_MASK \
    ((1u << 0) | (1u << 3) | (0xfu << 5) | (1u << 9) | \
     (0xfu << 10) | (3u << 14) | (7u << 25) | (1u << 30))
#define XHCI_RT_ERSTSZ       0x28
#define XHCI_RT_ERSTBA       0x30
#define XHCI_RT_ERDP         0x38
#define XHCI_CMD_RUN        (1u << 0)
#define XHCI_CMD_HCRST      (1u << 1)
#define XHCI_STS_HALTED     (1u << 0)
#define XHCI_STS_CNR        (1u << 11)
#define XHCI_STS_HSE        (1u << 2)
#define XHCI_STS_HCE        (1u << 12)
#define XHCI_LEGACY_BIOS    (1u << 16)
#define XHCI_LEGACY_OS      (1u << 24)

typedef struct xhci_caps {
    uint8_t cap_length;
    uint16_t version;
    uint8_t max_slots;
    uint16_t max_interrupters;
    uint8_t max_ports;
    uint8_t context_bytes;
    uint16_t scratchpad_buffers;
    uint8_t dma_64bit;
    uint32_t doorbell_offset;
    uint32_t runtime_offset;
} xhci_caps_t;

typedef struct xhci_port_protocol {
    uint8_t major;
    uint8_t minor;
    uint8_t slot_type;
} xhci_port_protocol_t;

typedef struct xhci_probe_result {
    uint8_t port;
    uint8_t slot;
    uint16_t vendor;
    uint16_t product;
    uint16_t config_bytes;
    usb_bot_interface_t bot; /* configuration=0 means no BOT interface */
    usb_hub_interface_t hub_interface; /* configuration=0 means no Hub */
    usb_hub_descriptor_t hub;
    uint8_t hub_protocol; /* 0=full-speed, 1=single TT, 2=multi TT */
    uint8_t inquiry_ok;
    uint64_t block_count; /* logical blocks after successful capacity read */
    uint32_t block_size;
} xhci_probe_result_t;

struct xhci_dma_state;
struct xhci_dma_pages;
struct xhci_device_dma;

/* Read only the first mapped MMIO page. No controller state is changed. */
int xhci_parse_caps(const volatile void *mmio, size_t mapped_bytes,
                    xhci_caps_t *result);
/* Indexed by one-based root port number. Unassigned entries have major=0. */
int xhci_parse_protocols(const volatile void *mmio, size_t mapped_bytes,
                         const xhci_caps_t *caps,
                         xhci_port_protocol_t result[256]);
/* Read only an assigned, one-based root port's PORTSC. */
int xhci_read_root_port(const volatile void *mmio, size_t mapped_bytes,
                        const xhci_caps_t *caps,
                        const xhci_port_protocol_t ports[256],
                        uint8_t port, uint32_t *status);
/* On a USB2 protocol root port, assert PR and wait for PRC/PED. The caller
 * must have cleared old CSC and started the controller. */
int xhci_reset_usb2_root_port(volatile void *mmio, size_t mapped_bytes,
                              const xhci_caps_t *caps,
                              const xhci_port_protocol_t ports[256],
                              uint8_t port, uint8_t *speed_id);
/* Claim legacy ownership, halt and reset. No rings or DMA are started. */
int xhci_prepare_controller(volatile void *mmio, size_t mapped_bytes,
                             const xhci_caps_t *caps);
/* Program DCBAAP only while HCHalted; no Run/Stop transition. */
int xhci_install_dcbaa(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps, uint64_t physical);
/* Set up a polled primary event ring and command ring while halted. */
int xhci_configure_rings(volatile void *mmio, size_t mapped_bytes,
                         const xhci_caps_t *caps,
                         const struct xhci_dma_state *dma);
/* Runs one No Op command, then stops the HC. -2 means halt was not observed. */
int xhci_probe_command_ring(volatile void *mmio, size_t mapped_bytes,
                            const xhci_caps_t *caps,
                            struct xhci_dma_state *dma);
/* Address one standard SuperSpeed root device, then disable the slot.
 * Return 1 if none is present; -2 if halt was not observed (retain DMA). */
int xhci_probe_slot(volatile void *mmio, size_t mapped_bytes,
                    const xhci_caps_t *caps,
                    const xhci_port_protocol_t ports[256],
                    struct xhci_dma_state *dma,
                    const struct xhci_dma_pages *pages,
                    struct xhci_device_dma *device,
                    xhci_probe_result_t *result);
/* Keep RUN, DCBAA and Slot DMA live for a supported root device.
 * Return 0 for BOT disk, 2 for USB2 Hub, 1 for unbound/absent device;
 * -2 means DMA is unsafe to free. */
int xhci_open_root_slot(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps,
                       const xhci_port_protocol_t ports[256],
                       struct xhci_dma_state *dma,
                       const struct xhci_dma_pages *pages,
                       struct xhci_device_dma *device,
                       xhci_probe_result_t *result);
/* Probe exactly one one-based root port; return codes match open_root_slot. */
int xhci_open_root_port(volatile void *mmio, size_t mapped_bytes,
                       const xhci_caps_t *caps,
                       const xhci_port_protocol_t ports[256], uint8_t port,
                       struct xhci_dma_state *dma,
                       const struct xhci_dma_pages *pages,
                       struct xhci_device_dma *device,
                       xhci_probe_result_t *result);
/* Disable the retained Slot and free its DMA without stopping a healthy HC.
 * On failure, stop the HC before freeing. -2 means no safe DMA barrier was
 * confirmed (including invalid Slot ownership); retain the device pages. */
int xhci_close_slot(volatile void *mmio, const xhci_caps_t *caps,
                        struct xhci_dma_state *dma,
                        const struct xhci_dma_pages *pages,
                        struct xhci_device_dma *device, uint8_t slot);
/* One serialized 1–8 sector BOT command on an already open Slot.
 * A valid CSW reporting USB_BOT_COMMAND_FAILED ends this command without
 * losing BOT synchronization. Other transfer errors require recovery or
 * Slot teardown before another command. Invalid arguments perform no I/O. */
#define XHCI_BOT_INVALID_REQUEST -4
/* A matched Bulk STALL Transfer Event left the endpoint Halted.
 * The BOT read/write API propagates this only for CBW transport. */
#define XHCI_BULK_STALL -5
/* CSW read STALL: clear Bulk IN HALT and attempt one more CSW. */
#define XHCI_BOT_CSW_STALL -6
/* Data phase STALL: clear the data endpoint HALT, then receive CSW. */
#define XHCI_BOT_DATA_STALL -7
int xhci_bot_rw_4k(volatile void *mmio, const xhci_caps_t *caps,
                    struct xhci_dma_state *dma,
                    struct xhci_device_dma *device, uint8_t slot,
                    uint64_t block_count, uint64_t lba, uint8_t sectors,
                    void *buffer, int write, uint32_t tag);
/* BOT Reset Recovery after a completed transfer requiring resynchronization,
 * or after a matched CBW/CSW STALL. Other pending TDs are not recoverable here.
 * A TT child supplies clear_tt_bulk before a halted endpoint is reused. */
int xhci_bot_reset_recovery(volatile void *mmio, const xhci_caps_t *caps,
                            struct xhci_dma_state *dma,
                            struct xhci_device_dma *device, uint8_t slot,
                            const usb_bot_interface_t *bot);
/* 0 = retried CSW says the original command passed with complete data;
 * 1 = command failed but BOT is synchronized; -1 = recovery failed. */
int xhci_bot_retry_stalled_csw(volatile void *mmio, const xhci_caps_t *caps,
                                struct xhci_dma_state *dma,
                                struct xhci_device_dma *device,
                                uint8_t slot, const usb_bot_interface_t *bot,
                                uint32_t tag, uint16_t expected_bytes);
/* Same result contract as xhci_bot_retry_stalled_csw. */
int xhci_bot_finish_stalled_data(volatile void *mmio,
                                  const xhci_caps_t *caps,
                                  struct xhci_dma_state *dma,
                                  struct xhci_device_dma *device,
                                  uint8_t slot, const usb_bot_interface_t *bot,
                                  int data_in, uint32_t tag,
                                  uint16_t expected_bytes);
int init_xhci_controller(uint8_t bus, uint8_t dev, uint8_t func);

#endif
