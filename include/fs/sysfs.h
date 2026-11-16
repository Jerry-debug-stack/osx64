#ifndef OS_SYSFS_H
#define OS_SYSFS_H

#include "fs/fs.h"

extern struct super_operations sysfs_super_ops;
int sysfs_populate_boot_info(void);
/* The caller holds VFS mount_lock and namespace_lock for writing. */
int sysfs_block_register_locked(struct block_device *dev);
int sysfs_block_unregister_locked(struct block_device *dev);
/* PCI enumeration calls this before driver matching, without VFS locks. */
int sysfs_pci_register(uint8_t bus, uint8_t slot, uint8_t function,
                       uint16_t vendor, uint16_t device, uint32_t class_code,
                       uint8_t revision, uint16_t subsystem_vendor,
                       uint16_t subsystem_device, bool has_subsystem);

#endif
