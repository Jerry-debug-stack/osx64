#include "boot_user_bundle.h"
#include "const.h"
#include "fs/fs.h"
#include "fs/fcntl.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "view/view.h"
#include "user_boot.h"

/* The PXE user bundle contains the complete static userland.  Keep a
 * generous bound while still rejecting absurd/malformed module sizes. */
#define USER_BUNDLE_MAX_BYTES (96U * 1024U * 1024U)
#define TAR_BLOCK_BYTES 512U
#define BUNDLE_PATH_BYTES 128U

typedef struct {
    char path[BUNDLE_PATH_BYTES];
    uint32_t size;
    uint32_t mode;
    uint8_t directory;
} bundle_entry_t;

static int tar_number(const uint8_t *field, unsigned length, uint32_t *value)
{
    uint32_t number = 0;
    unsigned i = 0;
    while (i < length && (field[i] == ' ' || field[i] == 0))
        i++;
    unsigned digits = 0;
    while (i < length && field[i] >= '0' && field[i] <= '7') {
        if (number > (UINT32_MAX - 7) / 8)
            return -1;
        number = number * 8 + field[i++] - '0';
        digits++;
    }
    while (i < length && (field[i] == ' ' || field[i] == 0))
        i++;
    if (!digits || i != length)
        return -1;
    *value = number;
    return 0;
}

static int tar_path(const uint8_t *header, bundle_entry_t *entry)
{
    unsigned length = 0;
    while (length < 100 && header[length])
        length++;
    if (length == 100 || length < 3 || length >= BUNDLE_PATH_BYTES || header[0] != 'o' ||
        header[1] != 's' || header[2] != '/')
        return -1;
    for (unsigned i = 345; i < 500; i++)
        if (header[i])
            return -1; /* No ustar prefix or long names. */
    unsigned component_start = 0;
    for (unsigned i = 0; i < length; i++) {
        uint8_t c = header[i];
        if (c < 0x21 || c > 0x7e || c == '\\')
            return -1;
        if (c == '/') {
            unsigned n = i - component_start;
            if (!n || (n == 1 && header[component_start] == '.') ||
                (n == 2 && header[component_start] == '.' && header[component_start + 1] == '.'))
                return -1;
            component_start = i + 1;
        }
    }
    if (component_start == length) {
        if (!entry->directory)
            return -1;
        length--;
    } else {
        unsigned n = length - component_start;
        if ((n == 1 && header[component_start] == '.') ||
            (n == 2 && header[component_start] == '.' && header[component_start + 1] == '.'))
            return -1;
    }
    for (unsigned i = 0; i < length; i++)
        entry->path[i] = header[i];
    entry->path[length] = 0;
    return 0;
}

static int tar_entry(const uint8_t *archive, uint32_t remaining, bundle_entry_t *entry,
                     uint32_t *advance)
{
    if (remaining < TAR_BLOCK_BYTES)
        return -1;
    const uint8_t *header = archive;
    uint32_t stored_checksum, size, mode;
    if (header[257] != 'u' || header[258] != 's' || header[259] != 't' || header[260] != 'a' ||
        header[261] != 'r' || tar_number(header + 148, 8, &stored_checksum) != 0 ||
        tar_number(header + 124, 12, &size) != 0 || tar_number(header + 100, 8, &mode) != 0)
        return -1;
    uint32_t checksum = 0;
    for (unsigned i = 0; i < TAR_BLOCK_BYTES; i++)
        checksum += i >= 148 && i < 156 ? ' ' : header[i];
    if (checksum != stored_checksum)
        return -1;
    *entry = (bundle_entry_t){.size = size, .mode = mode & 0777, .directory = header[156] == '5'};
    if (header[156] != 0 && header[156] != '0' && header[156] != '5')
        return -1;
    if ((entry->directory && size != 0) || tar_path(header, entry) != 0)
        return -1;
    uint64_t total = TAR_BLOCK_BYTES + ((uint64_t)size + 511) / 512 * 512;
    if (total > remaining || total > UINT32_MAX)
        return -1;
    *advance = total;
    return 0;
}

static int bundle_walk(const uint8_t *archive, uint32_t length, int install, uint32_t *file_count)
{
    uint32_t offset = 0;
    uint32_t files = 0;
    int has_osh = 0, has_sh = 0;
    while (offset + TAR_BLOCK_BYTES <= length) {
        const uint8_t *header = archive + offset;
        int zero = 1;
        for (unsigned i = 0; i < TAR_BLOCK_BYTES; i++)
            if (header[i]) {
                zero = 0;
                break;
            }
        if (zero) {
            if (offset + 2 * TAR_BLOCK_BYTES > length)
                return -1;
            for (uint32_t i = offset; i < length; i++)
                if (archive[i])
                    return -1;
            if (!has_osh || !has_sh)
                return -1;
            *file_count = files;
            return 0;
        }
        bundle_entry_t entry;
        uint32_t advance;
        if (tar_entry(header, length - offset, &entry, &advance) != 0)
            return -1;
        if (!entry.directory) {
            files++;
            if (strcmp(entry.path, "os/bin/osh") == 0)
                has_osh = 1;
            if (strcmp(entry.path, "os/bin/sh") == 0)
                has_sh = 1;
        }
        if (install) {
            char path[BUNDLE_PATH_BYTES + 6] = "/run/";
            size_t base = strlen(path);
            size_t name = strlen(entry.path);
            memcpy(path + base, entry.path, name + 1);
            if (entry.directory) {
                if (strcmp(entry.path, "os") != 0 && sys_mkdir(path, entry.mode) != 0)
                    return -1;
            } else {
                int fd = sys_open(path, O_WRONLY | O_CREAT | O_TRUNC, entry.mode);
                if (fd < 0)
                    return -1;
                ssize_t written =
                    kernel_write(fd, (const char *)header + TAR_BLOCK_BYTES, entry.size);
                int closed = sys_close(fd);
                if (written != entry.size || closed != 0)
                    return -1;
            }
        }
        offset += advance;
    }
    return -1;
}

int boot_user_bundle_mount(void)
{
    if (!boot_user_module)
        return 0;
    uint32_t start, end;
    if (boot_module_first(&start, &end) != 0)
        return -1;
    if (end <= start || end - start > USER_BUNDLE_MAX_BYTES)
        return -1;
    const uint8_t *archive = easy_phy2linear(start);
    uint32_t files = 0;
    if (bundle_walk(archive, end - start, 0, &files) != 0)
        return -1;
    if (vfs_mount(NULL, MODULE_USER_ROOT, FS_TYPE_RAMFS) != 0 ||
        bundle_walk(archive, end - start, 1, &files) != 0)
        return -1;
    wb_printf("[  BOOT ] user bundle mounted at %s (%u files)\n", MODULE_USER_ROOT, files);
    return 0;
}
