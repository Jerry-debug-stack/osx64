#ifndef OS_BASE_TEXTUTIL_H
#define OS_BASE_TEXTUTIL_H

#include "sysapi.h"

#define TEXT_MAX_LINE_BYTES (64U * 1024U)

typedef struct text_line_reader {
    /* Input file and dynamically owned current line. */
    int fd;
    char *line;
    size_t length;
    size_t capacity;
    /* Buffered input and the current cursor within it. */
    char block[4096];
    size_t position;
    size_t used;
    int eof;
} text_line_reader_t;

int text_open_input(const char *path);
int text_write(const void *bytes, size_t length);
/* Returns 1 for a line, 0 at EOF, -1 for a read, allocation, or length error. */
int text_line_next(text_line_reader_t *reader);
void text_line_free(text_line_reader_t *reader);

#endif
