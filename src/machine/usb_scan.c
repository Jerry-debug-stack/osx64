#include "machine/usb/scan.h"
#include "const.h"
#include "uconst.h"
#include "lib/safelist.h"
#include "lib/timer.h"
#include "task.h"
#include "fs/fs.h"
#include "fs/block.h"
#include "view/view.h"

/* Only topology threads enumerate devices. The syscall publishes a request
 * and waits without holding a controller, VFS, or block-device lock. */
static mutex_t scan_lock;
static mutex_t unplug_lock;
static uint64_t requested[USB_SCAN_HOST_COUNT];
static uint64_t finished[USB_SCAN_HOST_COUNT];
static uint64_t unplug_requested;
static uint64_t unplug_disk_id;
static uint64_t unplug_done[USB_SCAN_HOST_COUNT];
static int unplug_result[USB_SCAN_HOST_COUNT];

void usb_scan_init(void)
{
    mutex_init(&scan_lock);
    mutex_init(&unplug_lock);
}

uint64_t usb_scan_generation(enum usb_scan_host host)
{
    return __atomic_load_n(&requested[host], __ATOMIC_ACQUIRE);
}

void usb_scan_finished(enum usb_scan_host host, uint64_t generation)
{
    __atomic_store_n(&finished[host], generation, __ATOMIC_RELEASE);
}

static int usb_scan_wait(enum usb_scan_host host, uint64_t generation)
{
    static const char *const names[USB_SCAN_HOST_COUNT] = {
        "EHCI", "UHCI", "xHCI"
    };
    uint64_t start = hpet_time_ns();
    while (__atomic_load_n(&finished[host], __ATOMIC_ACQUIRE) < generation) {
        if (hpet_time_ns() - start >= 30 * 1000000000ULL) {
            wb_printf("[ USB ] %s scan timed out (request %lu, done %lu)\n",
                      names[host], (unsigned long)generation,
                      (unsigned long)__atomic_load_n(&finished[host],
                                                      __ATOMIC_ACQUIRE));
            return OS_ERR_TIMEOUT;
        }
        sys_yield();
    }
    return 0;
}

int sys_usb_scan(void)
{
    mutex_lock(&scan_lock);
    /* EHCI must hand full/low-speed root ports to its UHCI companion first. */
    uint64_t ehci = __atomic_add_fetch(&requested[USB_SCAN_EHCI], 1,
                                       __ATOMIC_RELEASE);
    uint64_t xhci = __atomic_add_fetch(&requested[USB_SCAN_XHCI], 1,
                                       __ATOMIC_RELEASE);
    int result = usb_scan_wait(USB_SCAN_EHCI, ehci);
    int xhci_result = usb_scan_wait(USB_SCAN_XHCI, xhci);
    /* A stalled EHCI must not suppress the companion or an independent xHCI
     * scan. UHCI starts only after EHCI has handed off its root ports (or its
     * wait has expired). Report the first failure after all hosts were tried. */
    uint64_t uhci = __atomic_add_fetch(&requested[USB_SCAN_UHCI], 1,
                                       __ATOMIC_RELEASE);
    int uhci_result = usb_scan_wait(USB_SCAN_UHCI, uhci);
    if (result == 0) result = xhci_result;
    if (result == 0) result = uhci_result;
    mutex_unlock(&scan_lock);
    return result;
}

uint64_t usb_unplug_generation(void)
{
    return __atomic_load_n(&unplug_requested, __ATOMIC_ACQUIRE);
}

uint64_t usb_unplug_disk_id(void)
{
    return unplug_disk_id;
}

void usb_unplug_finished(enum usb_scan_host host, uint64_t generation,
                         enum usb_unplug_result result)
{
    if (host < 0 || host >= USB_SCAN_HOST_COUNT || !generation ||
        generation != usb_unplug_generation() ||
        __atomic_load_n(&unplug_done[host], __ATOMIC_ACQUIRE) >= generation)
        return;
    unplug_result[host] = result;
    __atomic_store_n(&unplug_done[host], generation, __ATOMIC_RELEASE);
}

/* Timeout leaves the request in place. A later caller cannot publish a new
 * disk ID until every owner has acknowledged this generation. */
int usb_unplug_request(uint64_t disk_id)
{
    mutex_lock(&unplug_lock);
    uint64_t previous = usb_unplug_generation();
    for (int host = 0; host < USB_SCAN_HOST_COUNT; host++)
        if (previous && __atomic_load_n(&unplug_done[host],
                                         __ATOMIC_ACQUIRE) < previous) {
            mutex_unlock(&unplug_lock);
            return OS_ERR_BUSY;
        }
    if (previous == UINT64_MAX) {
        mutex_unlock(&unplug_lock);
        return OS_ERR_TOO_LARGE;
    }
    uint64_t generation = previous + 1;
    unplug_disk_id = disk_id;
    for (int host = 0; host < USB_SCAN_HOST_COUNT; host++)
        unplug_result[host] = USB_UNPLUG_NOT_FOUND;
    __atomic_store_n(&unplug_requested, generation, __ATOMIC_RELEASE);

    uint64_t start = hpet_time_ns();
    for (;;) {
        int waiting = 0;
        for (int host = 0; host < USB_SCAN_HOST_COUNT; host++)
            waiting |= __atomic_load_n(&unplug_done[host],
                                        __ATOMIC_ACQUIRE) < generation;
        if (!waiting) break;
        if (hpet_time_ns() - start >= 30 * 1000000000ULL) {
            mutex_unlock(&unplug_lock);
            return OS_ERR_TIMEOUT;
        }
        sys_yield();
    }
    int safe = 0;
    for (int host = 0; host < USB_SCAN_HOST_COUNT; host++) {
        if (unplug_result[host] == USB_UNPLUG_SAFE) safe++;
        else if (unplug_result[host] == USB_UNPLUG_BUSY) {
            mutex_unlock(&unplug_lock);
            return OS_ERR_BUSY;
        }
        else if (unplug_result[host] != USB_UNPLUG_NOT_FOUND) {
            mutex_unlock(&unplug_lock);
            return OS_ERR_IO;
        }
    }
    mutex_unlock(&unplug_lock);
    return safe == 1 ? 0 : safe == 0 ? OS_ERR_NOT_FOUND : OS_ERR_BAD_FORMAT;
}

int sys_usb_unplug(const char *path)
{
    if (!path) return OS_ERR_INVALID;
    int lookup_status;
    dentry_t *entry = vfs_lookup_status(get_current()->cwd, path,
                                         &lookup_status);
    if (!entry)
        return lookup_status == VFS_LOOKUP_MISSING ? OS_ERR_NOT_FOUND :
               lookup_status;
    int result = OS_ERR_INVALID;
    if (entry->inode && (entry->flags & DENTRY_BLOCK_DEV)) {
        block_device_t *disk = entry->inode->private_data;
        if (disk && disk->type == BLOCK_DISK && disk->removable_usb) {
            if (__atomic_load_n(&disk->state, __ATOMIC_ACQUIRE) == BLOCK_ONLINE)
                result = usb_unplug_request(disk->id);
            else
                result = OS_ERR_BUSY;
        }
    }
    dentry_put(entry);
    return result;
}
