#ifndef OS_USB_CONFIG_H
#define OS_USB_CONFIG_H

#include <stdint.h>

/* Bound untrusted wTotalLength before allocating or issuing a control read. */
#define USB_CONFIG_MAX_LENGTH 4096
/* Bound the first hub implementation's per-port state and bitmap buffers. */
#define USB_HUB_MAX_PORTS 16
#define USB_HUB_BITMAP_BYTES ((USB_HUB_MAX_PORTS + 1 + 7) / 8)

typedef struct usb_bot_interface {
    uint8_t configuration;
    uint8_t interface_number;
    uint8_t bulk_in;
    uint8_t bulk_out;
    uint16_t bulk_in_packet;
    uint16_t bulk_out_packet;
} usb_bot_interface_t;

typedef struct usb_hub_interface {
    uint8_t configuration;
    uint8_t interface_number;
    uint8_t interrupt_in;
    uint8_t interval;
    uint16_t interrupt_packet;
} usb_hub_interface_t;

typedef struct usb_hub_descriptor {
    uint8_t ports;
    uint16_t characteristics;
    uint8_t power_good_2ms;
    uint8_t controller_current_ma;
    uint8_t removable[USB_HUB_BITMAP_BYTES];
} usb_hub_descriptor_t;

/* Validate the first 8 bytes before configuring endpoint zero. */
int usb_device_ep0_packet_size(const uint8_t *descriptor, uint16_t length,
                               int high_speed, uint8_t *packet_size);
int usb_device_descriptor_valid(const uint8_t *descriptor, uint16_t length,
                                uint8_t expected_packet_size);
/* USB 2.0 high-speed hubs report device class 9 and protocol 1 or 2. */
int usb_high_speed_hub_protocol(const uint8_t *descriptor, uint16_t length);
/* USB 2.0 §11.24.2.3: bulk endpoint behind a single- or multi-TT HS Hub. */
int usb_hub_clear_tt_bulk_setup(uint8_t setup[8], uint8_t hub_protocol,
                                uint8_t downstream_port, uint8_t address,
                                uint8_t endpoint_address);
/* SET_ADDRESS failure uses address 0, endpoint 0, Control OUT. */
int usb_hub_clear_tt_address_setup(uint8_t setup[8],
                                   uint8_t hub_protocol,
                                   uint8_t downstream_port);
/* Control endpoint 0; direction refers to the failed split transaction. */
int usb_hub_clear_tt_control_setup(uint8_t setup[8],
                                   uint8_t hub_protocol,
                                   uint8_t downstream_port,
                                   uint8_t address, uint8_t direction_in);
/* Return a single- or multi-TT Hub to its post-configuration TT state. */
int usb_hub_reset_tt_setup(uint8_t setup[8], uint8_t hub_protocol,
                           uint8_t downstream_port);

/* Return 0 on success, -1 for malformed descriptors, -2 if no BOT interface. */
int usb_config_total_length(const uint8_t *header, uint16_t header_length,
                            uint16_t *total_length);
int usb_find_bot_interface(const uint8_t *config, uint16_t length,
                           usb_bot_interface_t *result);
int usb_find_hub_interface(const uint8_t *config, uint16_t length,
                           usb_hub_interface_t *result);
int usb_parse_hub_descriptor(const uint8_t *data, uint16_t length,
                             usb_hub_descriptor_t *result);

#endif
