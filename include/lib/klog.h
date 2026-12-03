#ifndef OS_KLOG_H
#define OS_KLOG_H

#include <stddef.h>

enum klog_level {
    KLOG_DEBUG,
    KLOG_INFO,
    KLOG_WARN,
    KLOG_ERROR,
    KLOG_CRITICAL,
};

/* The append path is bounded, allocation-free, and safe under IRQ-disabled
 * locks. It never calls the console, UART, or filesystem. */
void klog_append(enum klog_level level, const char *source,
                 const char *message, size_t length);
/* Fatal paths may already hold the log lock.  Drop the record rather than
 * deadlock; the caller must also use an emergency output channel. */
void klog_append_emergency(enum klog_level level, const char *source,
                           const char *message, size_t length);
void klogf(enum klog_level level, const char *source,
           const char *fmt, ...);
int klog_dev_init(void);
void klog_notify_worker(void *arg);

#endif
