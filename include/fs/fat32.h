#ifndef OS_FAT32_H
#define OS_FAT32_H

#include "fs/fs.h"

extern super_operations_t fat32_super_ops;
void fat32_fill_stat(const inode_t *inode, stat_t *stat);

#endif
