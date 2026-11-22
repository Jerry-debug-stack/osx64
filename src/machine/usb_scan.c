#include "machine/usb/scan.h"
#include "const.h"
#include "lib/safelist.h"
#include "lib/timer.h"
#include "task.h"
#include "fs/fs.h"
#include "fs/block.h"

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
    uint64_t start = atomic_64_read(&wall_clock_ticks);
    while (__atomic_load_n(&finished[host], __ATOMIC_ACQUIRE) < generation) {
        if (atomic_64_read(&wall_clock_ticks) - start >= 30 * CLOCK_FREQ)
            return -1;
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
    if (result == 0) result = usb_scan_wait(USB_SCAN_XHCI, xhci);
    if (result == 0) {
        uint64_t uhci = __atomic_add_fetch(&requested[USB_SCAN_UHCI], 1,
                                           __ATOMIC_RELEASE);
        result = usb_scan_wait(USB_SCAN_UHCI, uhci);
    }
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
            return -1;
        }
    if (previous == UINT64_MAX) {
        mutex_unlock(&unplug_lock);
        return -1;
    }
    uint64_t generation = previous + 1;
    unplug_disk_id = disk_id;
    for (int host = 0; host < USB_SCAN_HOST_COUNT; host++)
        unplug_result[host] = USB_UNPLUG_NOT_FOUND;
    __atomic_store_n(&unplug_requested, generation, __ATOMIC_RELEASE);

    uint64_t start = atomic_64_read(&wall_clock_ticks);
    for (;;) {
        int waiting = 0;
        for (int host = 0; host < USB_SCAN_HOST_COUNT; host++)
            waiting |= __atomic_load_n(&unplug_done[host],
                                        __ATOMIC_ACQUIRE) < generation;
        if (!waiting) break;
        if (atomic_64_read(&wall_clock_ticks) - start >= 30 * CLOCK_FREQ) {
            mutex_unlock(&unplug_lock);
            return -1;
        }
        sys_yield();
    }
    int safe = 0;
    for (int host = 0; host < USB_SCAN_HOST_COUNT; host++) {
        if (unplug_result[host] == USB_UNPLUG_SAFE) safe++;
        else if (unplug_result[host] != USB_UNPLUG_NOT_FOUND) {
            mutex_unlock(&unplug_lock);
            return -1;
        }
    }
    mutex_unlock(&unplug_lock);
    return safe == 1 ? 0 : -1;
}

int sys_usb_unplug(const char *path)
{
    if (!path) return -1;
    dentry_t *entry = vfs_lookup(get_current()->cwd, path);
    if (!entry) return -1;
    int result = -1;
    if (entry->inode && (entry->flags & DENTRY_BLOCK_DEV)) {
        block_device_t *disk = entry->inode->private_data;
        if (disk && disk->type == BLOCK_DISK && disk->removable_usb &&
            __atomic_load_n(&disk->state, __ATOMIC_ACQUIRE) == BLOCK_ONLINE)
            result = usb_unplug_request(disk->id);
    }
    dentry_put(entry);
    return result;
}
