#include "textutil.h"
#include "uconst.h"
#include "uio.h"
#include "mem.h"

int text_parse_count(const char *value, size_t max, size_t *result)
{
    if (!value || !*value || !result) return -1;
    size_t count = 0;
    for (const char *p = value; *p; p++) {
        if (*p < '0' || *p > '9') return -1;
        size_t digit = (size_t)(*p - '0');
        if (digit > max || count > (max - digit) / 10) return -1;
        count = count * 10 + digit;
    }
    *result = count;
    return 0;
}

int text_open_input(const char *path)
{
    return path ? open(path, O_RDONLY, 0) : 0;
}

int text_write(const void *bytes, size_t length)
{
    return u_write_all(1, bytes, length) == (ssize_t)length ? 0 : -1;
}

int text_line_next(text_line_reader_t *reader)
{
    reader->length = 0;
    for (;;) {
        if (reader->position == reader->used) {
            if (reader->eof) return reader->length ? 1 : 0;
            ssize_t amount = read(reader->fd, reader->block, sizeof(reader->block));
            if (amount < 0) return -1;
            if (amount == 0) {
                reader->eof = 1;
                return reader->length ? 1 : 0;
            }
            reader->position = 0;
            reader->used = (size_t)amount;
        }
        char byte = reader->block[reader->position++];
        if (reader->length == TEXT_MAX_LINE_BYTES) return -1;
        if (reader->length == reader->capacity) {
            size_t larger = reader->capacity ? reader->capacity * 2 : 256;
            if (larger > TEXT_MAX_LINE_BYTES) larger = TEXT_MAX_LINE_BYTES;
            char *line = realloc(reader->line, larger);
            if (!line) return -1;
            reader->line = line;
            reader->capacity = larger;
        }
        reader->line[reader->length++] = byte;
        if (byte == '\n') return 1;
    }
}

void text_line_free(text_line_reader_t *reader)
{
    free(reader->line);
    reader->line = NULL;
    reader->capacity = reader->length = 0;
}
