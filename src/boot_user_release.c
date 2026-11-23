#include "user_boot.h"
#include "release_select.h"
#include "fs/fs.h"
#include "fs/fcntl.h"
#include "lib/string.h"
#include "view/view.h"
#include "uconst.h"

static char disk_user_root[48] = DISK_USER_ROOT;

/* install-root first moves the old tree aside, then moves the staged tree
 * into place. If power is lost between those renames, repair the missing
 * default path before starting user services. */
static void recover_disk_user_root(void)
{
    int fd = sys_open(DISK_USER_ROOT "/bin/bash", O_RDONLY, 0);
    if (fd >= 0) {
        stat_t st;
        int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
        sys_close(fd);
        if (ready) return;
    }
    const char *previous = RELEASE_META "/install-previous";
    fd = sys_open(RELEASE_META "/install-previous/bin/bash", O_RDONLY, 0);
    if (fd < 0) return;
    stat_t st;
    int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
    sys_close(fd);
    if (!ready) return;
    if (sys_rename(previous, DISK_USER_ROOT) == 0) {
        if (sys_sync() != 0)
            wb_printf("[  BOOT ] restored disk user root; sync failed\n");
        else
            wb_printf("[  BOOT ] restored interrupted user install\n");
    } else {
        /* A read-only or damaged root may still be able to run the old
         * userspace, leaving repair to the operator. */
        memcpy(disk_user_root, previous, strlen(previous) + 1);
        wb_printf("[  BOOT ] disk root missing; using %s\n", previous);
    }
}

const char *boot_user_root(void)
{
    return boot_user_module ? MODULE_USER_ROOT : disk_user_root;
}

static int read_record(const char *path, release_record_t *record)
{
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    char extra;
    int valid = kernel_read(fd, (char *)record, sizeof(*record)) ==
                sizeof(*record) && kernel_read(fd, &extra, 1) == 0 &&
                release_record_valid(record);
    sys_close(fd);
    return valid ? 0 : -1;
}

static int release_in_store(const char *store, const char *id,
                            char root[48])
{
    char path[80];
    char marker[RELEASE_ID_LENGTH + 1];
    char extra;
    sprintf(path, "%s/%s/.release-ready", sizeof(path), store, id);
    int fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    int ready = kernel_read(fd, marker, sizeof(marker)) == sizeof(marker) &&
                kernel_read(fd, &extra, 1) == 0 &&
                memcmp(marker, id, RELEASE_ID_LENGTH) == 0 &&
                marker[RELEASE_ID_LENGTH] == '\n';
    sys_close(fd);
    if (!ready) return 0;
    sprintf(path, "%s/%s/bin/bash", sizeof(path), store, id);
    fd = sys_open(path, O_RDONLY, 0);
    if (fd < 0) return 0;
    stat_t st;
    ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
    sys_close(fd);
    if (ready) sprintf(root, "%s/%s", 48, store, id);
    return ready;
}

static int release_ready(const char *id, char root[48])
{
    if (strcmp(id, "legacy") == 0) {
        int fd = sys_open(DISK_USER_ROOT "/bin/bash", O_RDONLY, 0);
        if (fd < 0) return 0;
        stat_t st;
        int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
        sys_close(fd);
        if (ready) strcpy(root, DISK_USER_ROOT);
        return ready;
    }
    return release_in_store(RELEASE_STORE, id, root);
}

void boot_user_release_init(void)
{
    recover_disk_user_root();
    release_record_t record[2];
    int valid[2] = {
        read_record(RELEASE_SELECT_0, &record[0]) == 0,
        read_record(RELEASE_SELECT_1, &record[1]) == 0
    };
    int first = valid[1] && (!valid[0] ||
                record[1].generation > record[0].generation) ? 1 : 0;
    for (int attempt = 0; attempt < 2; attempt++) {
        int index = attempt ? 1 - first : first;
        if (!valid[index] ||
            !release_ready(record[index].id, disk_user_root)) continue;
        wb_printf("[  BOOT ] disk user release %s (generation %u)\n",
                  record[index].id, record[index].generation);
        return;
    }
    wb_printf("[  BOOT ] using disk user root %s\n", disk_user_root);
}
