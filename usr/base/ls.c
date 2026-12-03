#include "sysapi.h"
#include "uconst.h"
#include "mem.h"
#include "uprintf.h"
#include "dirent_iter.h"
#include "ustring.h"

static int entry_name_valid(const dirent_t *entry, size_t capacity)
{
    size_t header = offsetof(dirent_t, d_name);
    if (entry->d_reclen <= header || entry->d_reclen > capacity)
        return 0;
    size_t length = entry->d_reclen - header;
    for (size_t i = 0; i < length; i++)
        if (entry->d_name[i] == 0)
            return i > 0;
    return 0;
}

static void mode_string(uint32_t mode, char out[11])
{
    switch (mode & S_IFMT) {
        case S_IFDIR:
            out[0] = 'd';
            break;
        case S_IFREG:
            out[0] = '-';
            break;
        case S_IFBLK:
            out[0] = 'b';
            break;
        case S_IFCHR:
            out[0] = 'c';
            break;
        case S_IFIFO:
            out[0] = 'p';
            break;
        case S_IFLNK:
            out[0] = 'l';
            break;
        default:
            out[0] = '?';
            break;
    }
    static const uint32_t bits[9] = {0400, 0200, 0100, 0040, 0020, 0010, 0004, 0002, 0001};
    static const char letters[3] = {'r', 'w', 'x'};
    for (int i = 0; i < 9; i++)
        out[i + 1] = mode & bits[i] ? letters[i % 3] : '-';
    out[10] = 0;
}

static int print_entry(const char *path, const char *name, int detailed, int known_directory)
{
    if (!detailed) {
        printf("%s%s ", name, known_directory ? "/" : "");
        return 0;
    }
    int fd = open(path, O_RDONLY, 0);
    stat_t st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0)
            close(fd);
        printf("?????????? ? %s\n", name);
        return 1;
    }
    close(fd);
    char mode[11];
    mode_string(st.mode, mode);
    uint64_t bytes = st.file_size;
    if (st.block_size > 1 && bytes <= UINT64_MAX / st.block_size)
        bytes *= st.block_size;
    printf("%s %lu %s\n", mode, bytes, name);
    return 0;
}

int main(char *argv[])
{
    int detailed = 0;
    const char *path = NULL;
    for (int i = 0; argv && argv[i]; i++) {
        if (strcmp(argv[i], "-l") == 0 && !detailed)
            detailed = 1;
        else if (!path && argv[i][0] != '-')
            path = argv[i];
        else {
            dprintf(2, "usage: ls [-l] [path]\n");
            exit(2);
        }
    }
    char *current = NULL;
    if (!path) {
        current = malloc(USER_PATH_MAX_BYTES);
        if (!current || getcwd(current, USER_PATH_MAX_BYTES) != 0) {
            free(current);
            dprintf(2, "ls: cannot get current directory\n");
            exit(1);
        }
        path = current;
    }
    int fd = open(path, O_RDONLY, 0);
    stat_t st;
    if (fd < 0 || fstat(fd, &st) != 0) {
        if (fd >= 0)
            close(fd);
        dprintf(2, "ls: cannot open %s\n", path);
        free(current);
        exit(1);
    }
    if (!S_ISDIR(st.mode)) {
        close(fd);
        int status = print_entry(path, path, detailed, 0);
        if (!detailed)
            printf("\n");
        free(current);
        exit(status);
    }

    char *full = malloc(USER_PATH_MAX_BYTES);
    if (!full) {
        close(fd);
        free(current);
        exit(1);
    }
    size_t prefix = strlen(path);
    int status = 0;
    dirent_iter_t dir_iter;
    dirent_iter_init(&dir_iter, fd);
    dirent_t *entry;
    while ((entry = dirent_iter_next(&dir_iter)) != NULL) {
        if (!entry_name_valid(entry, entry->d_reclen)) {
            status = 1;
            break;
        }
        const char *name = entry->d_name;
        size_t length = strlen(name);
        size_t slash = prefix && path[prefix - 1] != '/';
        if (prefix + slash + length >= USER_PATH_MAX_BYTES) {
            printf("ls: path too long: %s\n", name);
            status = 1;
            continue;
        }
        memcpy(full, path, prefix);
        if (slash)
            full[prefix] = '/';
        memcpy(full + prefix + slash, name, length + 1);
        if (print_entry(full, name, detailed, entry->d_type == DT_DIR))
            status = 1;
    }
    if (dir_iter.error < 0) {
        dprintf(2, "ls: cannot read %s (%d)\n", path, dir_iter.error);
        status = 1;
    }
    if (!detailed)
        printf("\n");
    free(full);
    close(fd);
    free(current);
    exit(status);
}
