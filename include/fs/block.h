#ifndef OS_BLOCK_H
#define OS_BLOCK_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
#include "lib/safelist.h"
#include "lib/atomic.h"

struct inode;

enum block_device_type { BLOCK_DISK, BLOCK_PARTITION };

enum block_device_state {
    BLOCK_ONLINE = 0,
    BLOCK_QUIESCING = 1,
    BLOCK_OFFLINE = 2,
};

enum block_bus {
    BLOCK_BUS_UNKNOWN = 0,
    BLOCK_BUS_AHCI,
    BLOCK_BUS_USB,
};

typedef struct block_device {
    /* Stable identity, geometry and enumeration metadata. */
    uint64_t id;
    enum block_device_type type;
    char name[18];
    uint64_t block_size;
    uint64_t total_blocks;
    /* Identity is captured at enumeration, before the disk is published.
     * link_kbps is the negotiated signaling rate, not measured throughput. */
    enum block_bus bus;
    uint32_t pci_address;    // PCI bus/device/function, in config address bit positions
    uint8_t controller_port; // AHCI: zero-based port; USB: one-based root port
    uint32_t link_kbps;
    char model[41];
    char serial[21];
    char firmware[9];
    uint16_t vendor_id;
    uint16_t product_id;
    uint32_t usb_speed_kbps;

    /* Driver-owned state and callbacks. */
    void *private_data;
    int (*read)(struct block_device *dev, uint64_t lba, uint32_t count, void *buffer);
    int (*write)(struct block_device *dev, uint64_t lba, uint32_t count, const void *buffer);
    /* Complete earlier writes to the disk's nonvolatile medium. */
    int (*flush)(struct block_device *dev);

    /* I/O admission, writeback and object lifetime. */
    uint32_t state;            /* Accessed atomically; zero-initialized means ONLINE. */
    uint32_t in_flight_io;     /* Includes requests before their second state check. */
    uint64_t writes_completed; /* Includes failed writes that may be partial. */
    uint64_t writes_flushed;   /* Completed writes at the last successful flush. */
    uint32_t open_files;       /* Counts file objects, not duplicated descriptors. */
    rwlock_t write_gate;       /* Raw-sector RMW takes this exclusively. */
    rwlock_t cache_gate;       /* Flush takes this exclusively. */
    mutex_t flush_lock;
    uint32_t cache_error; /* Sticky writeback error rejects new cached writes. */
    uint8_t removable_usb;
    atomic_t refcount; /* Registration, devfs inode and partitions hold refs. */

    /* Namespace publication. */
    list_head_t global_list;
    struct dentry *fs_dentry;
} block_device_t;

typedef struct partition {
    /* Must be first: block-device pointers are cast back to partition_t. */
    block_device_t device;
    block_device_t *parent;
    list_head_t sibling_link;
    struct super_block *mounted_sb;

    /* Partition geometry and persistent identifiers. */
    uint64_t start_lba;
    uint64_t sector_count;
    uint8_t bootable;
    uint8_t part_type;
    uint8_t gpt;
    uint8_t type_guid[16];
    uint8_t unique_guid[16];
    char *uuid;
} partition_t;

typedef struct real_device {
    /* Must be first: block-device pointers are cast back to real_device_t. */
    block_device_t device;
    spin_list_head_t children;
    list_head_t device_list_item;
} real_device_t;

typedef struct {
    uint64_t global_block_id; /* Incremented atomically. */
    uint64_t block_device_id; /* Incremented atomically. */
    spin_list_head_t block_list;
    spin_list_head_t device_list;
} block_manager_t;

_Static_assert(offsetof(partition_t, device) == 0, "partition block-device prefix");
_Static_assert(offsetof(real_device_t, device) == 0, "disk block-device prefix");

/* On failure the device is unpublished and remains owned by the caller.
 * locked means the caller already holds the VFS mount and namespace write locks. */
int block_register(block_device_t *dev, bool locked);
int block_unregister(block_device_t *dev);
/* The caller must already own a reference or hold a stable parent/namespace
 * reference. The last put releases the block object. */
void block_get(block_device_t *dev);
void block_put(block_device_t *dev);
int block_devfs_inode_delete(struct inode *inode);
/* Quiesce rejects new I/O. Finish succeeds after all admitted driver callbacks
 * return; it does not unregister or free the disk, partitions, or driver data.
 * Callers must preserve their lifetime while any VFS user can reach them. */
int block_disk_quiesce(block_device_t *disk);
/* Manual removal: fail while the disk or a partition is open or mounted.
 * On success, new I/O is gated; the caller must still drain in-flight I/O
 * and stop controller DMA before unpublishing the disk. */
int block_disk_prepare_unplug(block_device_t *disk);
/* Undo a failed manual unplug before the controller is stopped. */
int block_disk_cancel_unplug(block_device_t *disk);
/* Caller owns a disk reference; no VFS locks may be held across the callback. */
int block_flush_disk(block_device_t *disk);
/* Called by the topology worker after prepare_unplug, before stopping DMA.
 * Writes back software-cache data, then flushes the device's own cache. */
int block_disk_flush_quiesced(block_device_t *disk);
int block_disk_finish_offline(block_device_t *disk);
/* Flush every online physical disk, including unmounted raw disks. */
int block_flush_all(void);
/* Remove an OFFLINE disk and its partitions from /dev and the block lists.
 * Old open or mounted nodes keep their objects alive until final inode put. */
int block_disk_unpublish(block_device_t *disk);
int mbr_scan(block_device_t *disk, bool locked);
int gpt_scan(block_device_t *disk, bool locked);

#define MBR_SIGNATURE 0xAA55
#define MBR_PART_COUNT 4
#define GPT_PROTECTIVE_TYPE 0xEE

typedef struct {
    uint8_t bootable;
    uint8_t start_chs[3];
    uint8_t type;
    uint8_t end_chs[3];
    uint32_t start_lba;
    uint32_t sector_count;
} __attribute__((packed)) mbr_entry_t;

typedef struct {
    uint8_t bootstrap[446];
    mbr_entry_t entry[4];
    uint16_t signature;
} __attribute__((packed)) mbr_t;

_Static_assert(sizeof(mbr_entry_t) == 16, "MBR partition entry layout");
_Static_assert(sizeof(mbr_t) == 512, "MBR sector layout");
_Static_assert(offsetof(mbr_t, signature) == 510, "MBR signature offset");

#define PARTITION_LINUX 0x83
#define PARTITION_FAT32_CHS 0x0b
#define PARTITION_FAT32_LBA 0x0c
#define PARTITION_EFI_SYSTEM 0xef
#define FS_TYPE_RAMFS 0x1001
#define FS_TYPE_DEVFS 0x1002
#define FS_TYPE_SYSFS 0x1003

int partition_read(block_device_t *dev, uint64_t lba, uint32_t cnt, void *buf);
int partition_write(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf);
/* Filesystem writes may use the AHCI writeback cache. */
int partition_write_fs(block_device_t *dev, uint64_t lba, uint32_t cnt, const void *buf);
/* Refresh the cached partition UUID from the current filesystem superblock. */
int block_refresh_uuid(partition_t *part);
int write_uuid(partition_t *part, char uuid[37]);

#endif
