#ifndef OS_USB_SCAN_H
#define OS_USB_SCAN_H

#include <stdint.h>

enum usb_scan_host {
    USB_SCAN_EHCI,
    USB_SCAN_UHCI,
    USB_SCAN_XHCI,
    USB_SCAN_HOST_COUNT,
};

void usb_scan_init(void);
uint64_t usb_scan_generation(enum usb_scan_host host);
void usb_scan_finished(enum usb_scan_host host, uint64_t generation);
int sys_usb_scan(void);

enum usb_unplug_result {
    USB_UNPLUG_NOT_FOUND = 0,
    USB_UNPLUG_SAFE = 1,
    USB_UNPLUG_FAILED = -1,
    USB_UNPLUG_BUSY = -2,
};

/* A single request is observed and completed by each topology owner. The
 * disk ID is unique for the lifetime of the boot, so no driver pointer is
 * shared with a syscall that may time out. */
uint64_t usb_unplug_generation(void);
uint64_t usb_unplug_disk_id(void);
void usb_unplug_finished(enum usb_scan_host host, uint64_t generation,
                         enum usb_unplug_result result);
int usb_unplug_request(uint64_t disk_id);
int sys_usb_unplug(const char *path);

#endif
