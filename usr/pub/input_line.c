#include "uinput.h"
#include "sysapi.h"
#include "uconst.h"

int input_line_next(input_line_reader_t *reader, char *line, size_t capacity)
{
    if (!reader || !line || capacity == 0)
        return INPUT_LINE_ERROR;
    size_t read_size = reader->read_size ? reader->read_size : sizeof(reader->data);
    if (read_size > sizeof(reader->data))
        return INPUT_LINE_ERROR;
    termios_t terminal_mode;
    int canonical_tty =
        tty_getattr(reader->fd, &terminal_mode) == 0 && (terminal_mode.c_lflag & ICANON);
    if (canonical_tty)
        read_size = sizeof(reader->data);
    size_t used = 0;
    int invalid = 0;
    int terminal_record = 0;
    for (;;) {
        if (reader->pos == reader->count) {
            ssize_t n = read(reader->fd, reader->data, read_size);
            if (n == OS_ERR_TRUNCATED)
                return INPUT_LINE_TTY_OVERFLOW;
            if (n == OS_ERR_INTERRUPTED)
                return INPUT_LINE_INTERRUPTED;
            if (n < 0)
                return INPUT_LINE_ERROR;
            if (n == 0) {
                if (invalid)
                    return INPUT_LINE_INVALID;
                if (used == 0)
                    return INPUT_LINE_EOF;
                if (line[used - 1] == '\r')
                    used--;
                line[used] = '\0';
                return INPUT_LINE_READY;
            }
            reader->pos = 0;
            reader->count = (size_t)n;
            terminal_record = canonical_tty && (size_t)n < read_size;
        }
        char c = reader->data[reader->pos++];
        if (c == '\n') {
            if (invalid)
                return INPUT_LINE_INVALID;
            if (used && line[used - 1] == '\r')
                used--;
            line[used] = '\0';
            return INPUT_LINE_READY;
        }
        if (c == '\0') {
            invalid = 1;
        } else if (!invalid) {
            if (used + 1 == capacity)
                invalid = 1;
            else
                line[used++] = c;
        }
        if (terminal_record && reader->pos == reader->count) {
            if (invalid)
                return INPUT_LINE_INVALID;
            if (used && line[used - 1] == '\r')
                used--;
            line[used] = '\0';
            return INPUT_LINE_READY;
        }
    }
}
