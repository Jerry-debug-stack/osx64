#ifndef OS_USER_INPUT_H
#define OS_USER_INPUT_H

#include <stddef.h>
#include "uterminal.h"

typedef struct input_line_reader {
    int fd;
    /* One byte beyond the longest canonical record, so a short read marks
     * a Ctrl+D-terminated line even when it contains no newline. */
    char data[TTY_CANONICAL_LINE_MAX + 1];
    size_t pos;
    size_t count;
    size_t read_size; /* 0: buffered; 1: avoid prefetch on shared fd 0 */
} input_line_reader_t;

enum input_line_result {
    INPUT_LINE_INTERRUPTED = -4,
    INPUT_LINE_TTY_OVERFLOW = -3,
    INPUT_LINE_INVALID = -2,
    INPUT_LINE_ERROR = -1,
    INPUT_LINE_EOF = 0,
    INPUT_LINE_READY = 1,
};

/* On success, the output is NUL-terminated and excludes CR/LF. */
int input_line_next(input_line_reader_t *reader, char *line, size_t capacity);

#endif
