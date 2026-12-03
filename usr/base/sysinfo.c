#include "sysinfo.h"
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"
#include "dirent_iter.h"

int sysinfo_next_dir(int fd, char *name, size_t capacity)
{
    static dirent_iter_t iterator;
    static int iterator_fd = -1;
    if (!name || !capacity)
        return OS_ERR_INVALID;
    if (iterator_fd != fd) {
        dirent_iter_init(&iterator, fd);
        iterator_fd = fd;
    }
    dirent_t *entry;
    while ((entry = dirent_iter_next(&iterator)) != NULL) {
        if (entry->d_reclen <= offsetof(dirent_t, d_name) || !entry->d_name[0])
            continue;
        if (entry->d_type != DT_DIR)
            continue;
        size_t length = strlen(entry->d_name);
        if (length >= capacity)
            return OS_ERR_INVALID;
        memcpy(name, entry->d_name, length + 1);
        return 1;
    }
    int error = iterator.error;
    iterator_fd = -1;
    return error < 0 ? error : 0;
}

int sysinfo_read_attr(const char *dir, const char *attr, char *value, size_t capacity)
{
    if (!dir || !attr || !value || capacity < 2)
        return -1;
    size_t a = strlen(dir), b = strlen(attr);
    char path[192];
    if (!a || !b || a + b + 2 > sizeof(path))
        return -1;
    memcpy(path, dir, a);
    path[a] = '/';
    memcpy(path + a + 1, attr, b + 1);
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    size_t used = 0;
    int result = -1;
    while (used < capacity - 1) {
        ssize_t n = read(fd, value + used, capacity - 1 - used);
        if (n < 0)
            goto done;
        if (!n) {
            if (!used)
                goto done;
            value[used] = 0;
            if (value[used - 1] == '\n')
                value[used - 1] = 0;
            result = 0;
            goto done;
        }
        used += n;
    }
    /* A full buffer may still hold the entire value; check for EOF. */
    char extra;
    if (read(fd, &extra, 1) == 0) {
        value[used] = 0;
        if (used && value[used - 1] == '\n')
            value[used - 1] = 0;
        result = 0;
    }
done:
    close(fd);
    return result;
}
