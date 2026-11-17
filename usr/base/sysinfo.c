#include "sysinfo.h"
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"

int sysinfo_next_dir(int fd, char *name, size_t capacity)
{
    if (!name || !capacity) return OS_ERR_INVALID;
    _Alignas(dirent_t) char bytes[300];
    for (;;) {
        int result = getdent(fd, (dirent_t *)bytes, sizeof(bytes));
        if (result <= 0) return result;
        dirent_t *entry = (dirent_t *)bytes;
        size_t header = offsetof(dirent_t, d_name);
        if (entry->d_reclen <= header || entry->d_reclen != result)
            return OS_ERR_BAD_FORMAT;
        size_t length = entry->d_reclen - header;
        size_t n = 0;
        while (n < length && entry->d_name[n]) n++;
        if (n == length || !n) return OS_ERR_BAD_FORMAT;
        if (entry->d_type != DT_DIR) continue;
        if (n >= capacity) return OS_ERR_INVALID;
        memcpy(name, entry->d_name, n + 1);
        return 1;
    }
}

int sysinfo_read_attr(const char *dir, const char *attr,
                      char *value, size_t capacity)
{
    if (!dir || !attr || !value || capacity < 2) return -1;
    size_t a = strlen(dir), b = strlen(attr);
    char path[192];
    if (!a || !b || a + b + 2 > sizeof(path)) return -1;
    memcpy(path, dir, a);
    path[a] = '/';
    memcpy(path + a + 1, attr, b + 1);
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0) return -1;
    size_t used = 0;
    int result = -1;
    while (used < capacity - 1) {
        ssize_t n = read(fd, value + used, capacity - 1 - used);
        if (n < 0) goto done;
        if (!n) {
            if (!used) goto done;
            value[used] = 0;
            if (value[used - 1] == '\n') value[used - 1] = 0;
            result = 0;
            goto done;
        }
        used += n;
    }
    /* A full buffer may still hold the entire value; check for EOF. */
    char extra;
    if (read(fd, &extra, 1) == 0) {
        value[used] = 0;
        if (used && value[used - 1] == '\n') value[used - 1] = 0;
        result = 0;
    }
done:
    close(fd);
    return result;
}
