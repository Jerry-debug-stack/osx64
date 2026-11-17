#include "user_boot.h"
#include "release_select.h"
#include "fs/fs.h"
#include "fs/fcntl.h"
#include "lib/string.h"
#include "view/view.h"
#include "uconst.h"

static char disk_user_root[48] = DISK_USER_ROOT;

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
    if (fd < 0) {
        sprintf(path, "%s/%s/bash", sizeof(path), store, id);
        fd = sys_open(path, O_RDONLY, 0);
    }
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
        if (fd < 0) fd = sys_open(DISK_USER_ROOT "/bash", O_RDONLY, 0);
        if (fd < 0) return 0;
        stat_t st;
        int ready = kernel_fstat(fd, &st) == 0 && S_ISREG(st.mode);
        sys_close(fd);
        if (ready) strcpy(root, DISK_USER_ROOT);
        return ready;
    }
    return release_in_store(RELEASE_STORE, id, root) ||
           release_in_store(RELEASE_OLD_STORE, id, root);
}

static int read_slot(unsigned slot, release_record_t *record)
{
    const char *current = slot ? RELEASE_SELECT_1 : RELEASE_SELECT_0;
    const char *old = slot ? RELEASE_OLD_SELECT_1 : RELEASE_OLD_SELECT_0;
    if (read_record(current, record) == 0) return 0;
    return read_record(old, record);
}

void boot_user_release_init(void)
{
    release_record_t record[2];
    int valid[2] = {
        read_slot(0, &record[0]) == 0,
        read_slot(1, &record[1]) == 0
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
    wb_printf("[  BOOT ] using legacy disk user root %s\n", disk_user_root);
}
