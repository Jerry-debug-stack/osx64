#include "shell_readline.h"
#include "sysapi.h"
#include "uconst.h"
#include "uinput.h"
#include "uio.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"

static int send_bytes(const char *text, size_t length)
{
    return u_write_all(1, text, length) == (ssize_t)length ? 0 : -1;
}

static int send_string(const char *text)
{
    return send_bytes(text, strlen(text));
}

static int move_rows(char command, size_t rows)
{
    if (!rows) return 0;
    char sequence[32];
    u_format(sequence, sizeof(sequence), "\033[%u%c", (unsigned int)rows,
             command);
    return send_string(sequence);
}

typedef struct line_view {
    const char *prompt;
    size_t prompt_length;
    size_t old_cursor_offset;
    size_t old_end_offset;
    size_t columns;
    int drawn;
} line_view_t;

static int redraw(line_view_t *view, const char *line, size_t length,
                  size_t cursor)
{
    if (view->drawn) {
        size_t row = view->old_cursor_offset / view->columns;
        if (move_rows('A', row) || send_string("\r")) return -1;
        size_t old_rows = view->old_end_offset / view->columns + 1;
        for (size_t i = 0; i < old_rows; i++) {
            if (send_string("\033[2K")) return -1;
            if (i + 1 < old_rows &&
                (move_rows('B', 1) || send_string("\r"))) return -1;
        }
        if (move_rows('A', old_rows - 1) || send_string("\r")) return -1;
    }
    size_t end = view->prompt_length + length;
    size_t padding = (end + 1) % view->columns ? 1 : 2;
    if (send_bytes(view->prompt, view->prompt_length) ||
        send_bytes(line, length) || send_bytes("  ", padding)) return -1;
    end += padding;
    size_t target = view->prompt_length + cursor;
    if (move_rows('A', end / view->columns - target / view->columns) ||
        send_string("\r") || move_rows('C', target % view->columns))
        return -1;
    view->old_cursor_offset = target;
    view->old_end_offset = end;
    view->drawn = 1;
    return 0;
}

static void copy_line(char *dest, size_t *length, size_t *cursor,
                      const char *source, size_t capacity)
{
    size_t n = strlen(source);
    if (n >= capacity) n = capacity - 1;
    memcpy(dest, source, n);
    dest[n] = 0;
    *length = *cursor = n;
}

static void history_add(shell_history_t *history, const char *line)
{
    if (!*line || (history->count &&
        strcmp(history->items[history->count - 1], line) == 0)) return;
    size_t length = strlen(line);
    char *copy = malloc(length + 1);
    if (!copy) return;
    memcpy(copy, line, length + 1);
    if (history->count == SHELL_HISTORY_LIMIT) {
        free(history->items[0]);
        for (unsigned int i = 1; i < history->count; i++)
            history->items[i - 1] = history->items[i];
        history->count--;
    }
    history->items[history->count++] = copy;
}

void shell_history_free(shell_history_t *history)
{
    for (unsigned int i = 0; i < history->count; i++)
        free(history->items[i]);
    history->count = 0;
}

int shell_readline(int fd, const char *prompt, char *buffer, size_t capacity,
                   shell_history_t *history)
{
    if (!buffer || capacity < 2 || !history) return INPUT_LINE_ERROR;
    termios_t saved;
    tty_size_t size;
    if (tty_getattr(fd, &saved) || tty_getsize(fd, &size) ||
        size.columns < 2 || size.rows < 2)
        return INPUT_LINE_ERROR;
    termios_t raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO);
    if (tty_setattr(fd, &raw)) return INPUT_LINE_ERROR;
    line_view_t view = {
        .prompt = prompt,
        .prompt_length = strlen(prompt),
        .columns = size.columns,
    };
    char *scratch = malloc(capacity);
    int result = INPUT_LINE_ERROR;
    size_t length = 0, cursor = 0, scratch_length = 0;
    int browsing = -1, escape = 0, overlong = 0;
    buffer[0] = 0;
    if (!scratch || redraw(&view, buffer, length, cursor)) goto done;
    for (;;) {
        unsigned char c;
        ssize_t count = read(fd, (char *)&c, 1);
        if (count != 1) {
            result = count == 0 ? INPUT_LINE_EOF :
                     count == OS_ERR_INTERRUPTED ? INPUT_LINE_INTERRUPTED :
                     INPUT_LINE_ERROR;
            break;
        }
        if (escape == 1) {
            escape = c == '[' ? 2 : 0;
            if (escape) continue;
        } else if (escape == 2) {
            escape = 0;
            if (c == 'A' && history->count) {
                if (browsing < 0) {
                    memcpy(scratch, buffer, length + 1);
                    scratch_length = length;
                    browsing = history->count - 1;
                } else if (browsing > 0) browsing--;
                copy_line(buffer, &length, &cursor,
                          history->items[browsing], capacity);
            } else if (c == 'B' && browsing >= 0) {
                if ((unsigned int)(browsing + 1) < history->count) {
                    browsing++;
                    copy_line(buffer, &length, &cursor,
                              history->items[browsing], capacity);
                } else {
                    browsing = -1;
                    memcpy(buffer, scratch, scratch_length + 1);
                    length = cursor = scratch_length;
                }
            } else if (c == 'C' && cursor < length) cursor++;
            else if (c == 'D' && cursor) cursor--;
            else if (c == 'H') cursor = 0;
            else if (c == 'F') cursor = length;
            else if (c == '3') escape = 3;
            goto refresh;
        } else if (escape == 3) {
            escape = 0;
            if (c == '~' && cursor < length) {
                memmove(buffer + cursor, buffer + cursor + 1,
                        length - cursor);
                length--;
                browsing = -1;
            }
            goto refresh;
        }
        if (c == 0x1b) { escape = 1; continue; }
        if (c == '\r' || c == '\n') {
            cursor = length;
            if (redraw(&view, buffer, length, cursor) || send_string("\n"))
                result = INPUT_LINE_ERROR;
            else if (overlong) result = INPUT_LINE_INVALID;
            else {
                history_add(history, buffer);
                result = INPUT_LINE_READY;
            }
            break;
        }
        if (c == saved.c_cc[VEOF] && c) {
            if (!length) {
                result = send_string("\n") ? INPUT_LINE_ERROR : INPUT_LINE_EOF;
                break;
            }
            if (cursor < length) {
                memmove(buffer + cursor, buffer + cursor + 1,
                        length - cursor);
                length--;
                browsing = -1;
            }
            goto refresh;
        }
        if (c == 0x7f || c == '\b') {
            if (cursor) {
                memmove(buffer + cursor - 1, buffer + cursor,
                        length - cursor + 1);
                cursor--;
                length--;
                if (length + 1 < capacity) overlong = 0;
                browsing = -1;
            }
        } else if (c >= 32 && c != 0x7f) {
            /* Keep arbitrary non-control bytes, including UTF-8 sequences,
             * byte-transparent.  The terminal does not claim Unicode width
             * or glyph support yet, but SSH/serial input must not be lost. */
            if (length + 1 >= capacity) overlong = 1;
            else {
                memmove(buffer + cursor + 1, buffer + cursor,
                        length - cursor + 1);
                buffer[cursor++] = (char)c;
                length++;
                browsing = -1;
            }
        } else if (c == 1) {          /* Ctrl+A: beginning of line */
            cursor = 0;
        } else if (c == 5) {          /* Ctrl+E: end of line */
            cursor = length;
        } else if (c == 11) {         /* Ctrl+K: delete to end */
            length = cursor;
            buffer[length] = 0;
            browsing = -1;
        } else if (c == 21) {         /* Ctrl+U: delete to beginning */
            memmove(buffer, buffer + cursor, length - cursor + 1);
            length -= cursor;
            cursor = 0;
            browsing = -1;
        }
refresh:
        if (redraw(&view, buffer, length, cursor)) break;
    }
done:
    free(scratch);
    if (tty_setattr(fd, &saved)) return INPUT_LINE_ERROR;
    return result;
}
