#include "machine/usb/bot.h"

static uint32_t read_le32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void write_le32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = value;
    bytes[1] = value >> 8;
    bytes[2] = value >> 16;
    bytes[3] = value >> 24;
}

int usb_bot_make_cbw(uint8_t cbw[USB_BOT_CBW_LENGTH], uint32_t tag,
                     uint32_t transfer_length, uint8_t lun, int data_in,
                     const uint8_t *cdb, uint8_t cdb_length)
{
    if (!cbw || !cdb || cdb_length == 0 || cdb_length > 16 || lun > 15)
        return -1;

    for (int i = 0; i < USB_BOT_CBW_LENGTH; ++i)
        cbw[i] = 0;
    write_le32(cbw, 0x43425355);
    write_le32(cbw + 4, tag);
    write_le32(cbw + 8, transfer_length);
    cbw[12] = data_in ? 0x80 : 0;
    cbw[13] = lun;
    cbw[14] = cdb_length;
    for (uint8_t i = 0; i < cdb_length; ++i)
        cbw[15 + i] = cdb[i];
    return 0;
}

int usb_bot_check_csw(const uint8_t cbw[USB_BOT_CBW_LENGTH],
                      const uint8_t csw[USB_BOT_CSW_LENGTH],
                      uint8_t actual_length)
{
    if (!cbw) return USB_BOT_RESET_REQUIRED;
    return usb_bot_check_csw_fields(read_le32(cbw + 4),
                                     read_le32(cbw + 8), csw,
                                     actual_length);
}

int usb_bot_check_csw_fields(uint32_t tag, uint32_t expected_bytes,
                              const uint8_t csw[USB_BOT_CSW_LENGTH],
                              uint8_t actual_length)
{
    if (!csw || actual_length != USB_BOT_CSW_LENGTH ||
        read_le32(csw) != 0x53425355 ||
        read_le32(csw + 4) != tag)
        return USB_BOT_RESET_REQUIRED;

    uint32_t residue = read_le32(csw + 8);
    if (csw[12] == 2 || csw[12] > 2 || residue > expected_bytes)
        return USB_BOT_RESET_REQUIRED;
    if (csw[12] == 1 || residue != 0)
        return USB_BOT_COMMAND_FAILED;
    return 0;
}

static uint32_t read_be32(const uint8_t *bytes)
{
    return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
           ((uint32_t)bytes[2] << 8) | bytes[3];
}

static uint64_t read_be64(const uint8_t *bytes)
{
    return ((uint64_t)read_be32(bytes) << 32) | read_be32(bytes + 4);
}

static void write_be32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = value >> 24;
    bytes[1] = value >> 16;
    bytes[2] = value >> 8;
    bytes[3] = value;
}

static void write_be64(uint8_t *bytes, uint64_t value)
{
    write_be32(bytes, value >> 32);
    write_be32(bytes + 4, value);
}

int usb_scsi_capacity10(const uint8_t response[8], uint32_t *block_count,
                        uint32_t *block_size)
{
    if (!response || !block_count || !block_size) return -1;
    uint32_t last_lba = read_be32(response);
    uint32_t size = read_be32(response + 4);
    if (last_lba == UINT32_MAX || !size) return -1;
    *block_count = last_lba + 1;
    *block_size = size;
    return 0;
}

int usb_scsi_capacity16(const uint8_t response[32], uint64_t *block_count,
                        uint32_t *block_size)
{
    if (!response || !block_count || !block_size) return -1;
    uint64_t last_lba = read_be64(response);
    uint32_t size = read_be32(response + 8);
    if (last_lba == UINT64_MAX || !size) return -1;
    *block_count = last_lba + 1;
    *block_size = size;
    return 0;
}

int usb_scsi_capacity10_512(const uint8_t response[8],
                            uint32_t *block_count)
{
    uint32_t size, count;
    if (!block_count || usb_scsi_capacity10(response, &count, &size) != 0 ||
        size != 512)
        return -1;
    *block_count = count;
    return 0;
}

int usb_scsi_capacity16_512(const uint8_t response[32],
                            uint64_t *block_count)
{
    uint32_t size;
    uint64_t count;
    if (!block_count || usb_scsi_capacity16(response, &count, &size) != 0 ||
        size != 512)
        return -1;
    *block_count = count;
    return 0;
}

int usb_scsi_rw_cdb(uint8_t cdb[16], uint8_t *cdb_length,
                    uint64_t lba, uint32_t count, int write)
{
    if (!cdb || !cdb_length || !count || count > 65535 ||
        lba > UINT64_MAX - (count - 1) || (write != 0 && write != 1))
        return -1;
    for (unsigned i = 0; i < 16; i++) cdb[i] = 0;
    if (lba + count - 1 <= UINT32_MAX) {
        cdb[0] = write ? 0x2a : 0x28;
        write_be32(cdb + 2, (uint32_t)lba);
        cdb[7] = count >> 8;
        cdb[8] = count;
        *cdb_length = 10;
    } else {
        cdb[0] = write ? 0x8a : 0x88;
        write_be64(cdb + 2, lba);
        write_be32(cdb + 10, count);
        *cdb_length = 16;
    }
    return 0;
}

int usb_scsi_sense_retryable(const uint8_t response[18])
{
    if (!response || ((response[0] & 0x7f) != 0x70 &&
                      (response[0] & 0x7f) != 0x71) ||
        response[7] < 6)
        return 0;
    uint8_t key = response[2] & 0x0f;
    /* UNIT ATTENTION is expected after reset or media change. NOT READY
     * with ASC 04h means the logical unit is becoming ready. */
    return key == 0x06 || (key == 0x02 && response[12] == 0x04);
}

int usb_bot_reset_recovery(uint8_t interface_number, uint8_t bulk_in,
                           uint8_t bulk_out, usb_bot_control_fn control,
                           void *context)
{
    if (!control || !(bulk_in & 0x80) || (bulk_in & 0x70) ||
        !(bulk_in & 0x0f) || (bulk_out & 0xf0) ||
        !(bulk_out & 0x0f))
        return -1;

    uint8_t reset[8] = {0x21, 0xff, 0, 0, interface_number, 0, 0, 0};
    uint8_t clear_in[8] = {0x02, 0x01, 0, 0, bulk_in, 0, 0, 0};
    uint8_t clear_out[8] = {0x02, 0x01, 0, 0, bulk_out, 0, 0, 0};
    if (control(context, reset) != 0) return -1;
    if (control(context, clear_in) != 0) return -1;
    if (control(context, clear_out) != 0) return -1;
    return 0;
}
