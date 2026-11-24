#ifndef OS_USER_BOOT_H
#define OS_USER_BOOT_H

#include <stdbool.h>

#define DISK_USER_ROOT "/persist/os"
#define MODULE_USER_ROOT "/run/os"

extern bool boot_user_module;
const char *boot_user_root(void);
const char *boot_user_release(void);
void boot_user_release_init(void);
void boot_public_paths_init(void);

#endif
