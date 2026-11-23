#include "user_boot.h"
#include "fs/fs.h"
#include "fs/fcntl.h"
#include "lib/string.h"
#include "view/view.h"
#include "const.h"

extern char boot_release[16];

static char disk_user_root[80] = DISK_USER_ROOT;
static char active_release[16] = "fallback";

const char *boot_user_root(void)
{
    return boot_user_module ? MODULE_USER_ROOT : disk_user_root;
}

const char *boot_user_release(void)
{
    return boot_user_module ? "module" : active_release;
}

static int has_shell(const char *root)
{
    char path[100];
    sprintf(path, "%s/bin/bash", sizeof(path), root);
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    stat_t st;
    int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
    sys_close(fd);
    return ready;
}

static int recover_interrupted_legacy_install(void)
{
    const char *previous = "/root/.os/install-previous";
    if (!has_shell(previous)) return 0;
    if (sys_rename(previous, DISK_USER_ROOT) == 0) {
        (void)sys_sync();
        return has_shell(DISK_USER_ROOT);
    }
    memcpy(disk_user_root, previous, strlen(previous) + 1);
    wb_printf("[  BOOT ] interrupted legacy install; using %s\n", previous);
    return 1;
}

void boot_user_release_init(void)
{
    if (boot_user_module) return;

    char target[80];
    sprintf(target, "%s/%s", sizeof(target), DISK_USER_ROOT, boot_release);
    strcpy(active_release, boot_release);
    if (!has_shell(target)) {
        wb_printf("[  BOOT ] release %s unavailable; trying fallback\n",
                  boot_release);
        sprintf(target, "%s/fallback", sizeof(target), DISK_USER_ROOT);
        strcpy(active_release, "fallback");
    }
    if (!has_shell(target)) {
        /* Existing installations may still use the pre-version layout. */
        if (!has_shell(DISK_USER_ROOT) &&
            !recover_interrupted_legacy_install()) {
            wb_printf("[ PANIC ] no usable disk userspace\n");
            halt();
        }
        wb_printf("[  BOOT ] using pre-version disk userspace\n");
        strcpy(active_release, "legacy");
        return;
    }

    if (sys_rmdir(MODULE_USER_ROOT) == 0 &&
        sys_symlink(target, MODULE_USER_ROOT) == 0) {
        strcpy(disk_user_root, MODULE_USER_ROOT);
        wb_printf("[  BOOT ] %s -> %s\n", MODULE_USER_ROOT, target);
    } else {
        strcpy(disk_user_root, target);
        wb_printf("[  BOOT ] using %s; /run/os link unavailable\n", target);
    }
}
