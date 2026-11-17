#include "textutil.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"

#define TAIL_MAX_BYTES (8U * 1024U * 1024U)

typedef struct saved_line {
    char *bytes;
    size_t length;
} saved_line_t;

int main(char *argv[])
{
    size_t limit = 10;
    int arg = 0;
    if (argv && argv[0] && strcmp(argv[0], "-n") == 0) {
        if (!argv[1] || text_parse_count(argv[1], 1000, &limit) != 0) {
            dprintf(2, "usage: tail [-n N] [file] (N <= 1000)\n");
            exit(2);
        }
        arg = 2;
    }
    if (argv && argv[arg] && argv[arg][0] == '-' && arg == 0) {
        dprintf(2, "usage: tail [-n N] [file]\n");
        exit(2);
    }
    const char *path = argv ? argv[arg] : NULL;
    if (path && argv[arg + 1]) {
        dprintf(2, "usage: tail [-n N] [file]\n");
        exit(2);
    }
    int fd = text_open_input(path);
    if (fd < 0) {
        dprintf(2, "tail: cannot open %s\n", path);
        exit(1);
    }
    if (!limit) {
        if (fd != 0) close(fd);
        exit(0);
    }
    saved_line_t *ring = malloc(limit * sizeof(*ring));
    if (!ring) {
        if (fd != 0) close(fd);
        exit(1);
    }
    memset(ring, 0, limit * sizeof(*ring));
    text_line_reader_t reader = {.fd = fd};
    size_t seen = 0, bytes = 0;
    int status = 0;
    for (;;) {
        int next = text_line_next(&reader);
        if (next == 0) break;
        if (next < 0) { status = 1; break; }
        saved_line_t *slot = &ring[seen % limit];
        bytes -= slot->length;
        if (reader.length > TAIL_MAX_BYTES - bytes) {
            status = 1;
            break;
        }
        char *copy = malloc(reader.length);
        if (!copy) { status = 1; break; }
        memcpy(copy, reader.line, reader.length);
        free(slot->bytes);
        slot->bytes = copy;
        slot->length = reader.length;
        bytes += reader.length;
        seen++;
    }
    if (!status) {
        size_t count = seen < limit ? seen : limit;
        size_t first = seen < limit ? 0 : seen % limit;
        for (size_t i = 0; i < count; i++) {
            saved_line_t *slot = &ring[(first + i) % limit];
            if (text_write(slot->bytes, slot->length) != 0) {
                status = 1;
                break;
            }
        }
    }
    for (size_t i = 0; i < limit; i++) free(ring[i].bytes);
    free(ring);
    text_line_free(&reader);
    if (fd != 0) close(fd);
    if (status) dprintf(2, "tail: input, output, or line limit failed\n");
    exit(status);
}
