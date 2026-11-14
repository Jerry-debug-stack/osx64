#include "machine/usb/config.h"
#include "machine/usb/hub.h"

#define USB_DESC_CONFIG 2
#define USB_DESC_INTERFACE 4
#define USB_DESC_ENDPOINT 5
#define USB_CLASS_MASS_STORAGE 8
#define USB_SUBCLASS_SCSI 6
#define USB_PROTOCOL_BOT 0x50

int usb_device_ep0_packet_size(const uint8_t *descriptor, uint16_t length,
                               int high_speed, uint8_t *packet_size)
{
    if (!descriptor || !packet_size || length < 8 ||
        descriptor[0] != 18 || descriptor[1] != 1)
        return -1;

    uint8_t packet = descriptor[7];
    if (high_speed ? packet != 64 :
        (packet != 8 && packet != 16 && packet != 32 && packet != 64))
        return -1;
    *packet_size = packet;
    return 0;
}

int usb_device_descriptor_valid(const uint8_t *descriptor, uint16_t length,
                                uint8_t expected_packet_size)
{
    return (!descriptor || length < 18 || descriptor[0] != 18 ||
            descriptor[1] != 1 || descriptor[7] != expected_packet_size ||
            descriptor[17] == 0) ? -1 : 0;
}

int usb_high_speed_hub_protocol(const uint8_t *descriptor, uint16_t length)
{
    if (!descriptor || length < 18 || descriptor[0] != 18 ||
        descriptor[1] != 1 || descriptor[4] != 9 || descriptor[5] != 0 ||
        (descriptor[6] != 1 && descriptor[6] != 2))
        return -1;
    return descriptor[6];
}

int usb_hub_clear_tt_bulk_setup(uint8_t setup[8], uint8_t hub_protocol,
                                uint8_t downstream_port, uint8_t address,
                                uint8_t endpoint_address)
{
    if (!setup || (hub_protocol != 1 && hub_protocol != 2) ||
        !downstream_port || downstream_port > USB_HUB_MAX_PORTS ||
        !address || address > 127 || !(endpoint_address & 15u) ||
        (endpoint_address & 0x70u))
        return -1;
    uint16_t value = (endpoint_address & 15u) |
                     ((uint16_t)address << 4) | (2u << 11) |
                     ((uint16_t)(endpoint_address & 0x80u) << 8);
    setup[0] = 0x23; /* Host-to-hub, class, other (port/TT). */
    setup[1] = USB_HUB_REQ_CLEAR_TT_BUFFER;
    setup[2] = value;
    setup[3] = value >> 8;
    setup[4] = hub_protocol == 2 ? downstream_port : 1;
    setup[5] = setup[6] = setup[7] = 0;
    return 0;
}

int usb_hub_clear_tt_address_setup(uint8_t setup[8],
                                   uint8_t hub_protocol,
                                   uint8_t downstream_port)
{
    return usb_hub_clear_tt_control_setup(setup, hub_protocol,
                                           downstream_port, 0, 0);
}

int usb_hub_clear_tt_control_setup(uint8_t setup[8],
                                   uint8_t hub_protocol,
                                   uint8_t downstream_port,
                                   uint8_t address, uint8_t direction_in)
{
    if (!setup || (hub_protocol != 1 && hub_protocol != 2) ||
        !downstream_port || downstream_port > USB_HUB_MAX_PORTS ||
        address > 127 || direction_in > 1)
        return -1;
    uint16_t value = ((uint16_t)address << 4) |
                     ((uint16_t)direction_in << 15);
    setup[0] = 0x23;
    setup[1] = USB_HUB_REQ_CLEAR_TT_BUFFER;
    setup[2] = value;
    setup[3] = value >> 8;
    setup[4] = hub_protocol == 2 ? downstream_port : 1;
    setup[5] = setup[6] = setup[7] = 0;
    return 0;
}

int usb_hub_reset_tt_setup(uint8_t setup[8], uint8_t hub_protocol,
                           uint8_t downstream_port)
{
    if (!setup || (hub_protocol != 1 && hub_protocol != 2) ||
        !downstream_port || downstream_port > USB_HUB_MAX_PORTS)
        return -1;
    setup[0] = 0x23;
    setup[1] = USB_HUB_REQ_RESET_TT;
    setup[2] = setup[3] = 0;
    setup[4] = hub_protocol == 2 ? downstream_port : 1;
    setup[5] = setup[6] = setup[7] = 0;
    return 0;
}

int usb_config_total_length(const uint8_t *header, uint16_t header_length,
                            uint16_t *total_length)
{
    if (!header || !total_length || header_length < 9 ||
        header[0] != 9 || header[1] != USB_DESC_CONFIG)
        return -1;

    uint16_t total = (uint16_t)header[2] | ((uint16_t)header[3] << 8);
    if (total < header[0] || total > USB_CONFIG_MAX_LENGTH ||
        header[5] == 0)
        return -1;
    *total_length = total;
    return 0;
}

static void select_candidate(const usb_bot_interface_t *candidate, int valid,
                             usb_bot_interface_t *selected, int *found)
{
    if (valid && candidate->bulk_in && candidate->bulk_out && !*found) {
        *selected = *candidate;
        *found = 1;
    }
}

int usb_find_bot_interface(const uint8_t *config, uint16_t length,
                           usb_bot_interface_t *result)
{
    uint16_t total;
    uint16_t pos;
    usb_bot_interface_t candidate = {0};
    usb_bot_interface_t selected = {0};
    int candidate_valid = 0;
    int found = 0;
    int in_interface = 0;

    if (!result || usb_config_total_length(config, length, &total) != 0 ||
        total != length || config[0] > length)
        return -1;

    for (pos = config[0]; pos < length;) {
        uint8_t size;
        uint8_t type;
        if (length - pos < 2)
            return -1;
        size = config[pos];
        type = config[pos + 1];
        if (size < 2 || size > length - pos)
            return -1;

        if (type == USB_DESC_INTERFACE) {
            if (size < 9)
                return -1;
            select_candidate(&candidate, candidate_valid, &selected, &found);
            in_interface = 1;
            candidate_valid = config[pos + 3] == 0 &&
                              config[pos + 5] == USB_CLASS_MASS_STORAGE &&
                              config[pos + 6] == USB_SUBCLASS_SCSI &&
                              config[pos + 7] == USB_PROTOCOL_BOT;
            candidate = (usb_bot_interface_t){0};
            candidate.configuration = config[5];
            candidate.interface_number = config[pos + 2];
        } else if (type == USB_DESC_ENDPOINT) {
            if (size < 7 || !in_interface)
                return -1;
            if (candidate_valid && (config[pos + 3] & 3) == 2) {
                uint8_t endpoint = config[pos + 2];
                uint16_t packet = (uint16_t)config[pos + 4] |
                                  ((uint16_t)config[pos + 5] << 8);
                if ((endpoint & 0x70) || !(endpoint & 0x0f) ||
                    packet == 0 || packet > 1024)
                    return -1;
                if (endpoint & 0x80) {
                    if (candidate.bulk_in)
                        candidate_valid = 0;
                    candidate.bulk_in = endpoint;
                    candidate.bulk_in_packet = packet;
                } else {
                    if (candidate.bulk_out)
                        candidate_valid = 0;
                    candidate.bulk_out = endpoint;
                    candidate.bulk_out_packet = packet;
                }
            }
        } else if (type == USB_DESC_CONFIG) {
            return -1;
        }
        pos += size;
    }

    select_candidate(&candidate, candidate_valid, &selected, &found);
    if (!found)
        return -2;
    *result = selected;
    return 0;
}

int usb_find_hub_interface(const uint8_t *config, uint16_t length,
                           usb_hub_interface_t *result)
{
    uint16_t total;
    uint16_t pos;
    int in_hub = 0;
    int found = 0;
    usb_hub_interface_t candidate = {0};

    if (!result || usb_config_total_length(config, length, &total) != 0 ||
        total != length || config[0] > length)
        return -1;

    for (pos = config[0]; pos < length;) {
        if (length - pos < 2)
            return -1;
        uint8_t size = config[pos];
        uint8_t type = config[pos + 1];
        if (size < 2 || size > length - pos)
            return -1;
        if (type == USB_DESC_INTERFACE) {
            if (size < 9)
                return -1;
            in_hub = config[pos + 3] == 0 &&
                     config[pos + 4] >= 1 &&
                     config[pos + 5] == 9 &&
                     config[pos + 6] == 0;
            candidate = (usb_hub_interface_t){0};
            if (in_hub) {
                candidate.configuration = config[5];
                candidate.interface_number = config[pos + 2];
            }
        } else if (type == USB_DESC_ENDPOINT) {
            if (size < 7)
                return -1;
            if (in_hub && (config[pos + 3] & 3) == 3 &&
                (config[pos + 2] & 0x80) &&
                (config[pos + 2] & 0x70) == 0 &&
                (config[pos + 2] & 0x0f) && !candidate.interrupt_in) {
                uint16_t packet = (uint16_t)config[pos + 4] |
                                  ((uint16_t)config[pos + 5] << 8);
                if (packet && packet <= 1024 && config[pos + 6]) {
                    candidate.interrupt_in = config[pos + 2];
                    candidate.interrupt_packet = packet;
                    candidate.interval = config[pos + 6];
                    if (!found) {
                        *result = candidate;
                        found = 1;
                    }
                }
            }
        } else if (type == USB_DESC_CONFIG) {
            return -1;
        }
        pos += size;
    }
    return found ? 0 : -2;
}

int usb_parse_hub_descriptor(const uint8_t *data, uint16_t length,
                             usb_hub_descriptor_t *result)
{
    if (!data || !result || length < 7 || data[1] != 0x29 ||
        data[2] == 0 || data[2] > USB_HUB_MAX_PORTS)
        return -1;
    uint8_t bytes = (data[2] + 1 + 7) / 8;
    uint8_t power_bytes = (data[2] + 7) / 8;
    uint8_t minimum = 7 + bytes + power_bytes;
    if (data[0] < minimum || data[0] > length)
        return -1;
    *result = (usb_hub_descriptor_t){0};
    result->ports = data[2];
    result->characteristics = (uint16_t)data[3] | ((uint16_t)data[4] << 8);
    result->power_good_2ms = data[5];
    result->controller_current_ma = data[6];
    for (uint8_t i = 0; i < bytes; i++)
        result->removable[i] = data[7 + i];
    return 0;
}
