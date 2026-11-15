#ifndef OS_USB_BOT_H
#define OS_USB_BOT_H

#include <stdint.h>

#define USB_BOT_CBW_LENGTH 31
#define USB_BOT_CSW_LENGTH 13

#define USB_BOT_COMMAND_FAILED -1
#define USB_BOT_RESET_REQUIRED -2
/* Host submission/transport failed without a valid CSW; do not request sense. */
#define USB_BOT_TRANSPORT_FAILED -8

/* Zero is deliberately unsafe: a failed or incomplete probe cannot enable writes. */
typedef enum {
    USB_SCSI_CACHE_UNSAFE = 0,
    USB_SCSI_CACHE_WRITE_THROUGH,
    USB_SCSI_CACHE_WCE_DISABLED,
    USB_SCSI_CACHE_FLUSH10,
    USB_SCSI_CACHE_FLUSH16,
} usb_scsi_cache_policy_t;

typedef int (*usb_scsi_command_fn)(void *context, const uint8_t *cdb,
                                    uint8_t cdb_length, void *data,
                                    uint16_t data_length, int data_in);
/* MODE SENSE determines WCE. A successful SYNCHRONIZE CACHE with IMMED=0
 * establishes the flush path; otherwise, if WCE=1, try MODE SELECT to turn
 * it off and verify by reading the page again before allowing writes. */
usb_scsi_cache_policy_t usb_scsi_probe_cache(usb_scsi_command_fn command,
                                               void *context);
const char *usb_scsi_cache_policy_name(usb_scsi_cache_policy_t policy);

int usb_bot_make_cbw(uint8_t cbw[USB_BOT_CBW_LENGTH], uint32_t tag,
                     uint32_t transfer_length, uint8_t lun, int data_in,
                     const uint8_t *cdb, uint8_t cdb_length);

/* Returns 0 only for a complete successful command with no data residue. */
int usb_bot_check_csw(const uint8_t cbw[USB_BOT_CBW_LENGTH],
                      const uint8_t csw[USB_BOT_CSW_LENGTH],
                      uint8_t actual_length);
/* Same CSW check when the CBW buffer is no longer in scope. */
int usb_bot_check_csw_fields(uint32_t tag, uint32_t expected_bytes,
                              const uint8_t csw[USB_BOT_CSW_LENGTH],
                              uint8_t actual_length);

/* Return the device's logical block count and byte size. The caller decides
 * which block sizes its I/O and partition paths can support. */
int usb_scsi_capacity10(const uint8_t response[8], uint32_t *block_count,
                        uint32_t *block_size);
int usb_scsi_capacity16(const uint8_t response[32], uint64_t *block_count,
                        uint32_t *block_size);
/* Compatibility helpers for controllers that still require 512-byte blocks. */
int usb_scsi_capacity10_512(const uint8_t response[8],
                            uint32_t *block_count);
int usb_scsi_capacity16_512(const uint8_t response[32],
                            uint64_t *block_count);
/* Select READ/WRITE(10) or (16) without truncating the addressed range. */
int usb_scsi_rw_cdb(uint8_t cdb[16], uint8_t *cdb_length,
                    uint64_t lba, uint32_t count, int write);

/* Fixed-format REQUEST SENSE: retry only transient attention/readiness. */
int usb_scsi_sense_retryable(const uint8_t response[18]);

typedef int (*usb_bot_control_fn)(void *context, const uint8_t setup[8]);

/* Reset, clear bulk IN HALT, then clear bulk OUT HALT. */
int usb_bot_reset_recovery(uint8_t interface_number, uint8_t bulk_in,
                           uint8_t bulk_out, usb_bot_control_fn control,
                           void *context);

#endif
