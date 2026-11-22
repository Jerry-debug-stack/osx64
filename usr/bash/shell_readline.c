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

typedef struct line_view {
    const char *prompt;
    size_t prompt_length;
    size_t old_cursor_offset;
    size_t old_end_offset;
    size_t columns;
    int drawn;
} line_view_t;

static void view_update_offsets(line_view_t *view, size_t length,
                                size_t cursor)
{
    size_t end = view->prompt_length + length;
    size_t padding = (end + 1) % view->columns ? 1 : 2;

    view->old_cursor_offset = view->prompt_length + cursor;
    view->old_end_offset = end + padding;
}

static int replace_input(line_view_t *view, const char *line, size_t length,
                         size_t old_cursor)
{
    if (old_cursor) {
        char sequence[32];
        u_format(sequence, sizeof(sequence), "\033[%uD",
                 (unsigned int)old_cursor);
        if (send_string(sequence)) return -1;
    }
    if (send_string("\033[K") || send_bytes(line, length)) return -1;
    view_update_offsets(view, length, length);
    return 0;
}

static int redraw(line_view_t *view, const char *line, size_t length,
                  size_t cursor)
{
    if (view->drawn) {
        /* The prompt may start mid-line after output without a newline. */
        if (send_string("\0338")) return -1;
        size_t old_rows = view->old_end_offset / view->columns + 1;
        if (send_string("\033[K")) return -1;
        for (size_t i = 1; i < old_rows; i++) {
            if (send_string("\033[B\r\033[K")) return -1;
        }
        if (send_string("\0338")) return -1;
    } else {
        /* DEC save-cursor slot: prompt origin.  Do not use CSI s/u here:
         * many terminals alias it to the same slot as ESC 7/8. */
        if (send_string("\0337")) return -1;
    }
    size_t end = view->prompt_length + length;
    size_t padding = (end + 1) % view->columns ? 1 : 2;
    if (send_bytes(view->prompt, view->prompt_length) ||
        send_bytes(line, length) || send_bytes("  ", padding))
        return -1;
    size_t back = padding + (length - cursor);
    if (back) {
        char sequence[32];
        u_format(sequence, sizeof(sequence), "\033[%uD", (unsigned int)back);
        if (send_string(sequence)) return -1;
    }
    view->old_cursor_offset = view->prompt_length + cursor;
    view->old_end_offset = end + padding;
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
    int insert_mode = 1;
    buffer[0] = 0;
    if (send_string("\033[2 q") ||
        !scratch || redraw(&view, buffer, length, cursor)) goto done;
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
                size_t old_cursor = cursor;
                if (browsing < 0) {
                    memcpy(scratch, buffer, length + 1);
                    scratch_length = length;
                    browsing = history->count - 1;
                } else if (browsing > 0) browsing--;
                copy_line(buffer, &length, &cursor,
                          history->items[browsing], capacity);
                if (replace_input(&view, buffer, length, old_cursor)) break;
                continue;
            } else if (c == 'B' && browsing >= 0) {
                size_t old_cursor = cursor;
                if ((unsigned int)(browsing + 1) < history->count) {
                    browsing++;
                    copy_line(buffer, &length, &cursor,
                              history->items[browsing], capacity);
                } else {
                    browsing = -1;
                    memcpy(buffer, scratch, scratch_length + 1);
                    length = cursor = scratch_length;
                }
                if (replace_input(&view, buffer, length, old_cursor)) break;
                continue;
            } else if (c == 'C') {
                if (cursor < length) {
                    if (send_string("\033[C")) break;
                    cursor++;
                    view_update_offsets(&view, length, cursor);
                }
                continue;
            } else if (c == 'D') {
                if (cursor) {
                    if (send_string("\033[D")) break;
                    cursor--;
                    view_update_offsets(&view, length, cursor);
                }
                continue;
            } else if (c == 'H') {
                if (cursor) {
                    char sequence[32];
                    u_format(sequence, sizeof(sequence), "\033[%uD",
                             (unsigned int)cursor);
                    if (send_string(sequence)) break;
                    cursor = 0;
                    view_update_offsets(&view, length, cursor);
                }
                continue;
            } else if (c == 'F') {
                if (cursor < length) {
                    char sequence[32];
                    u_format(sequence, sizeof(sequence), "\033[%uC",
                             (unsigned int)(length - cursor));
                    if (send_string(sequence)) break;
                    cursor = length;
                    view_update_offsets(&view, length, cursor);
                }
                continue;
            } else if (c == '3') escape = 3;
            else if (c == '2') escape = 4;
            continue;
        } else if (escape == 4) {
            escape = 0;
            if (c == '~') {
                insert_mode = !insert_mode;
                if (send_string(insert_mode ? "\033[2 q" : "\033[4 q"))
                    break;
            }
            continue;
        } else if (escape == 3) {
            escape = 0;
            if (c == '~' && cursor < length) {
                if (send_string("\033[P")) break;
                memmove(buffer + cursor, buffer + cursor + 1,
                        length - cursor);
                length--;
                browsing = -1;
                view_update_offsets(&view, length, cursor);
            }
            continue;
        }
        if (c == 0x1b) { escape = 1; continue; }
        if (c == '\r' || c == '\n') {
            cursor = length;
            /* Do not redraw the prompt here.  The prompt may start in the
             * middle of a line after a command printed without a newline;
             * redraw() uses carriage return and would erase that output. */
            if (send_string("\n")) result = INPUT_LINE_ERROR;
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
                if (send_string("\033[P")) break;
                memmove(buffer + cursor, buffer + cursor + 1,
                        length - cursor);
                length--;
                browsing = -1;
                view_update_offsets(&view, length, cursor);
            }
            continue;
        }
        if (c == 0x7f || c == '\b') {
            if (!cursor) continue;
            if (cursor) {
                memmove(buffer + cursor - 1, buffer + cursor,
                        length - cursor + 1);
                cursor--;
                length--;
                if (length + 1 < capacity) overlong = 0;
                browsing = -1;
                if (cursor == length) {
                    /* The normal editing case is at the end of the line.
                     * Echo the erase directly so the prompt does not have to
                     * be redrawn at column zero. */
                    if (send_string("\b \b")) break;
                } else {
                    /* Delete the character before the cursor in place. */
                    if (send_string("\033[D\033[P")) break;
                }
                view_update_offsets(&view, length, cursor);
                continue;
            }
        } else if (c >= 32 && c != 0x7f) {
            /* Keep arbitrary non-control bytes, including UTF-8 sequences,
             * byte-transparent.  The terminal does not claim Unicode width
             * or glyph support yet, but SSH/serial input must not be lost. */
            if (length + 1 >= capacity) overlong = 1;
            else if (cursor == length) {
                /* Append directly.  This is the overwhelmingly common path
                 * and must not move the cursor to column zero, because the
                 * prompt may follow output that did not end in a newline. */
                char ch = (char)c;
                if (send_bytes(&ch, 1)) break;
                buffer[length++] = ch;
                cursor = length;
                buffer[length] = 0;
                browsing = -1;
                view_update_offsets(&view, length, cursor);
                continue;
            } else {
                char ch = (char)c;
                if (insert_mode) {
                    /* Insert at the cursor without redrawing the prompt. */
                    if (send_string("\033[@") || send_bytes(&ch, 1)) break;
                    memmove(buffer + cursor + 1, buffer + cursor,
                            length - cursor + 1);
                    buffer[cursor++] = ch;
                    length++;
                } else {
                    /* Overwrite the byte at the cursor in place. */
                    if (send_bytes(&ch, 1)) break;
                    buffer[cursor++] = ch;
                }
                browsing = -1;
                view_update_offsets(&view, length, cursor);
                continue;
            }
        } else if (c == 1) {          /* Ctrl+A: beginning of line */
            if (cursor) {
                char sequence[32];
                u_format(sequence, sizeof(sequence), "\033[%uD",
                         (unsigned int)cursor);
                if (send_string(sequence)) break;
                cursor = 0;
                view_update_offsets(&view, length, cursor);
            }
            continue;
        } else if (c == 5) {          /* Ctrl+E: end of line */
            if (cursor < length) {
                char sequence[32];
                u_format(sequence, sizeof(sequence), "\033[%uC",
                         (unsigned int)(length - cursor));
                if (send_string(sequence)) break;
                cursor = length;
                view_update_offsets(&view, length, cursor);
            }
            continue;
        } else if (c == 11) {         /* Ctrl+K: delete to end */
            if (cursor < length && send_string("\033[K")) break;
            length = cursor;
            buffer[length] = 0;
            browsing = -1;
            view_update_offsets(&view, length, cursor);
            continue;
        } else if (c == 21) {         /* Ctrl+U: delete to beginning */
            if (cursor) {
                char sequence[32];
                u_format(sequence, sizeof(sequence), "\033[%uD", (unsigned int)cursor);
                if (send_string(sequence)) break;
                u_format(sequence, sizeof(sequence), "\033[%uP", (unsigned int)cursor);
                if (send_string(sequence)) break;
                memmove(buffer, buffer + cursor, length - cursor + 1);
                length -= cursor;
                cursor = 0;
                browsing = -1;
                view_update_offsets(&view, length, cursor);
                continue;
            }
        }
    }
done:
    free(scratch);
    if (tty_setattr(fd, &saved)) return INPUT_LINE_ERROR;
    return result;
}
