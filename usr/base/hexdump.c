#include "textutil.h"
#include "uprintf.h"

static size_t format_line(char out[96], uint64_t offset, const unsigned char bytes[16],
                          size_t count)
{
    static const char hex[] = "0123456789abcdef";
    size_t used = 0;
    for (int shift = 60; shift >= 0; shift -= 4)
        out[used++] = hex[(offset >> shift) & 15];
    out[used++] = ' ';
    out[used++] = ' ';
    for (size_t i = 0; i < 16; i++) {
        out[used++] = i < count ? hex[bytes[i] >> 4] : ' ';
        out[used++] = i < count ? hex[bytes[i] & 15] : ' ';
        out[used++] = ' ';
    }
    out[used++] = ' ';
    out[used++] = '|';
    for (size_t i = 0; i < count; i++)
        out[used++] = bytes[i] >= 32 && bytes[i] <= 126 ? bytes[i] : '.';
    out[used++] = '|';
    out[used++] = '\n';
    return used;
}

int main(char *argv[])
{
    if (argv && argv[0] && argv[1]) {
        dprintf(2, "usage: hexdump [file]\n");
        exit(2);
    }
    const char *path = argv ? argv[0] : NULL;
    int fd = text_open_input(path);
    if (fd < 0) {
        dprintf(2, "hexdump: cannot open %s\n", path);
        exit(1);
    }
    uint64_t offset = 0;
    int status = 0;
    for (;;) {
        unsigned char bytes[16];
        size_t count = 0;
        while (count < sizeof(bytes)) {
            ssize_t got = read(fd, (char *)bytes + count, sizeof(bytes) - count);
            if (got < 0) {
                status = 1;
                break;
            }
            if (!got)
                break;
            count += (size_t)got;
        }
        if (status || !count)
            break;
        char line[96];
        size_t length = format_line(line, offset, bytes, count);
        if (text_write(line, length) != 0 || offset > UINT64_MAX - count) {
            status = 1;
            break;
        }
        offset += count;
        if (count < sizeof(bytes))
            break;
    }
    if (fd != 0)
        close(fd);
    if (status)
        dprintf(2, "hexdump: read or write failed\n");
    exit(status);
}
