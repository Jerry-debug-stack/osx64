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

static int has_program(const char *root, const char *name)
{
    char path[100];
    sprintf(path, "%s/bin/%s", sizeof(path), root, name);
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0)
        return 0;
    stat_t st;
    int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
    sys_close(fd);
    return ready;
}

/* Public names live on SYSTEM.  Reboot must accept links created on an
 * earlier boot, while refusing a conflicting persistent entry. */
static void require_dir(const char *path)
{
    int fd = sys_open(path, O_RDONLY | O_DIRECTORY, 0);
    if (fd >= 0) {
        sys_close(fd);
        return;
    }
    if (sys_mkdir(path, 0755) == 0)
        return;
    wb_printf("[ PANIC ] cannot create %s\n", path);
    halt();
}

static void require_link(const char *target, const char *link_path)
{
    if (sys_symlink(target, link_path) == 0)
        return;
    char actual[128];
    size_t length = strlen(target);
    int n = kernel_readlink(link_path, actual, sizeof(actual));
    if (n == (int)length && memcmp(actual, target, length) == 0)
        return;
    wb_printf("[ PANIC ] cannot link %s to %s\n", link_path, target);
    halt();
}

void boot_public_paths_init(void)
{
    require_dir("/etc");
    require_dir("/var");
    require_dir("/home");
    require_dir("/home/root");
    require_dir("/opt");
    require_dir("/local");
    require_dir("/local/bin");
    require_dir("/local/lib");
    require_dir("/usr");
    require_dir("/usr/lib");

    require_link("/home/root", "/root");
    require_link("/local", "/usr/local");
    require_link("/opt/osx64-sdk/current/sysroot/usr/include", "/usr/include");
    require_link("/run/os/bin", "/usr/bin");
    require_link("/usr/bin", "/bin");
}

void boot_user_release_init(void)
{
    if (boot_user_module)
        return;

    char target[80];
    sprintf(target, "%s/%s", sizeof(target), DISK_USER_ROOT, boot_release);
    strcpy(active_release, boot_release);
    if (!has_program(target, "osh") || !has_program(target, "sh")) {
        wb_printf("[ PANIC ] selected release %s missing shell; choose GRUB fallback\n",
                  boot_release);
        halt();
    }

    if (sys_rmdir(MODULE_USER_ROOT) != 0 || sys_symlink(target, MODULE_USER_ROOT) != 0) {
        wb_printf("[ PANIC ] cannot select /run/os release\n");
        halt();
    }
    strcpy(disk_user_root, MODULE_USER_ROOT);
    wb_printf("[  BOOT ] %s -> %s\n", MODULE_USER_ROOT, target);
}
