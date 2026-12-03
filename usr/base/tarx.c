/* Extract a plain ustar archive into an existing, empty directory.
 * This intentionally handles regular files and directories only. */
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BLOCK 512
#define MAX_ENTRIES 10000
#define MAX_BYTES (256ULL * 1024 * 1024)

static int exact(int fd, void *buffer, size_t count)
{
    unsigned char *at = buffer;
    while (count) {
        ssize_t got = read(fd, at, count);
        if (got <= 0)
            return -1;
        at += got;
        count -= got;
    }
    return 0;
}

static int octal(const unsigned char *field, size_t count, uint64_t *value)
{
    uint64_t number = 0;
    size_t i = 0;
    while (i < count && field[i] == ' ')
        i++;
    int digit = 0;
    for (; i < count && field[i] >= '0' && field[i] <= '7'; i++) {
        if (number > (UINT64_MAX - 7) / 8)
            return -1;
        number = number * 8 + field[i] - '0';
        digit = 1;
    }
    while (i < count && (field[i] == ' ' || !field[i]))
        i++;
    if (!digit || i != count)
        return -1;
    *value = number;
    return 0;
}

static int zero(const unsigned char *buffer)
{
    for (size_t i = 0; i < BLOCK; i++)
        if (buffer[i])
            return 0;
    return 1;
}

static size_t field_length(const unsigned char *field, size_t capacity)
{
    size_t length = 0;
    while (length < capacity && field[length])
        length++;
    return length;
}

static int member_path(const unsigned char *header, char *path, size_t capacity)
{
    size_t prefix = field_length(header + 345, 155);
    size_t name = field_length(header, 100);
    if (!name)
        return -1;
    size_t length = prefix + (prefix ? 1 : 0) + name;
    if (length >= capacity)
        return -1;
    if (prefix) {
        memcpy(path, header + 345, prefix);
        path[prefix] = '/';
    }
    memcpy(path + prefix + (prefix ? 1 : 0), header, name);
    path[length] = 0;
    while (path[0] == '.' && path[1] == '/') {
        memmove(path, path + 2, strlen(path + 2) + 1);
        length -= 2;
    }
    while (length && path[length - 1] == '/')
        path[--length] = 0;
    if (!length)
        return 0; /* The archive's ./ directory. */
    if (path[0] == '/')
        return -1;
    const char *part = path;
    for (const char *at = path;; at++) {
        if (*at == '/' || !*at) {
            size_t n = (size_t)(at - part);
            if (!n || (n == 1 && part[0] == '.') || (n == 2 && part[0] == '.' && part[1] == '.'))
                return -1;
            if (!*at)
                break;
            part = at + 1;
        } else if ((unsigned char)*at < 0x20 || *at == '\\')
            return -1;
    }
    return 0;
}

static int extract(int input, const char *destination)
{
    unsigned char header[BLOCK], buffer[4096];
    uint64_t total = 0;
    unsigned entries = 0;
    for (;;) {
        if (exact(input, header, BLOCK))
            return -1;
        if (zero(header)) {
            if (exact(input, header, BLOCK) || !zero(header))
                return -1;
            return 0;
        }
        uint64_t checksum, size, mode;
        if (memcmp(header + 257, "ustar", 5) || octal(header + 148, 8, &checksum) ||
            octal(header + 124, 12, &size) || octal(header + 100, 8, &mode) ||
            ++entries > MAX_ENTRIES || size > MAX_BYTES - total)
            return -1;
        unsigned sum = 0;
        for (unsigned i = 0; i < BLOCK; i++)
            sum += i >= 148 && i < 156 ? ' ' : header[i];
        if (sum != checksum)
            return -1;
        total += size;
        int directory = header[156] == '5';
        if ((!directory && header[156] && header[156] != '0') || (directory && size))
            return -1;
        char relative[260], target[512];
        if (member_path(header, relative, sizeof(relative)))
            return -1;
        if (!relative[0]) {
            if (!directory)
                return -1;
            continue;
        }
        size_t base = strlen(destination), name = strlen(relative);
        if (base + name + 2 > sizeof(target))
            return -1;
        memcpy(target, destination, base);
        target[base] = '/';
        memcpy(target + base + 1, relative, name + 1);
        if (directory) {
            if (mkdir(target, (mode_t)(mode & 0777)))
                return -1;
            continue;
        }
        int output = open(target, O_WRONLY | O_CREAT | O_EXCL, (mode_t)(mode & 0777));
        if (output < 0)
            return -1;
        uint64_t remaining = size;
        while (remaining) {
            size_t take = remaining < sizeof(buffer) ? remaining : sizeof(buffer);
            if (exact(input, buffer, take)) {
                close(output);
                return -1;
            }
            size_t at = 0;
            while (at < take) {
                ssize_t wrote = write(output, buffer + at, take - at);
                if (wrote <= 0) {
                    close(output);
                    return -1;
                }
                at += wrote;
            }
            remaining -= take;
        }
        if (close(output))
            return -1;
        size_t padding = (BLOCK - size % BLOCK) % BLOCK;
        if (padding && exact(input, buffer, padding))
            return -1;
    }
}

int main(int argc, char **argv)
{
    if (argc != 3) {
        fprintf(stderr, "usage: tarx archive.tar existing-empty-directory\n");
        return 2;
    }
    struct stat st;
    if (stat(argv[2], &st) || !S_ISDIR(st.st_mode)) {
        fprintf(stderr, "tarx: destination must be an existing directory\n");
        return 1;
    }
    int input = open(argv[1], O_RDONLY);
    if (input < 0) {
        perror("tarx: open");
        return 1;
    }
    int result = extract(input, argv[2]);
    int closed = close(input);
    if (result || closed) {
        fprintf(stderr, "tarx: invalid archive or extraction failed\n");
        return 1;
    }
    return 0;
}
