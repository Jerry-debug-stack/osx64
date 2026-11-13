#ifndef OS_USB_TIMEOUT_H
#define OS_USB_TIMEOUT_H

#include <stdint.h>

#define USB_HCD_REQUEST_TIMEOUT_SECONDS 120
#define USB_HCD_RETIRE_TIMEOUT_SECONDS 2

/* Unsigned subtraction also handles a wrapping tick counter. */
static inline int usb_hcd_timed_out(uint64_t started, uint64_t now,
                                    uint64_t interval)
{
    return now - started >= interval;
}

#endif
