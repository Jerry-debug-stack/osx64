#include "sysapi.h"
#include "uconst.h"
#include "uio.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"
#include "usignal.h"
#include "uutf8.h"
#include "uwidth.h"

#define COMMAND_CAPACITY 16
#define DISPLAY_LIMIT (1024 * 1024)
#define ESCAPE_WAIT_MS 60

enum edit_mode { MODE_NORMAL, MODE_INSERT, MODE_COMMAND };
enum edit_key { KEY_UP = 256, KEY_DOWN, KEY_RIGHT, KEY_LEFT, KEY_IGNORE };
static volatile int resize_pending;

static void window_resized(int signum)
{
    (void)signum;
    resize_pending = 1;
}

typedef struct editor {
    /* File text and cursor position. */
    char *path;
    char *text;
    size_t length;
    size_t capacity;
    size_t cursor;
    size_t goal_column;
    size_t top_line;
    size_t left_column;
    /* Rendered screen, size and mode. */
    char *display;
    size_t display_length;
    size_t display_capacity;
    unsigned int rows;
    unsigned int columns;
    enum edit_mode mode;
    char command[COMMAND_CAPACITY];
    size_t command_length;
    char message[96];
    int dirty;
    int running;
    int first_draw;
    int pending_byte;
    /* UTF-8 input may span several terminal reads. */
    unsigned char utf8_input[4];
    uint8_t utf8_length;
    uint8_t utf8_expected;
    termios_t saved_mode;
} editor_t;

static void message(editor_t *ed, const char *text)
{
    u_copy_string(ed->message, sizeof(ed->message), text);
}

static int reserve(editor_t *ed, size_t wanted)
{
    if (wanted <= ed->capacity)
        return 0;
    size_t capacity = ed->capacity ? ed->capacity : 1024;
    while (capacity < wanted) {
        if (capacity > SIZE_MAX / 2)
            return -1;
        capacity *= 2;
    }
    char *grown = realloc(ed->text, capacity);
    if (!grown)
        return -1;
    ed->text = grown;
    ed->capacity = capacity;
    return 0;
}

static int load_file(editor_t *ed)
{
    if (reserve(ed, 1024))
        return -1;
    ed->text[0] = 0;
    int fd = open(ed->path, O_RDONLY, 0);
    if (fd == OS_ERR_NOT_FOUND)
        return 0; /* A new file is created on :w. */
    if (fd < 0)
        return -1;
    stat_t stat;
    if (fstat(fd, &stat) || !S_ISREG(stat.mode)) {
        close(fd);
        return -1;
    }
    char chunk[4096];
    for (;;) {
        ssize_t count = read(fd, chunk, sizeof(chunk));
        if (count < 0 || (size_t)count > sizeof(chunk)) {
            close(fd);
            return -1;
        }
        if (!count)
            break;
        if (ed->length > SIZE_MAX - (size_t)count - 1 ||
            reserve(ed, ed->length + (size_t)count + 1)) {
            close(fd);
            return -1;
        }
        memcpy(ed->text + ed->length, chunk, count);
        ed->length += count;
        ed->text[ed->length] = 0;
    }
    return close(fd);
}

static size_t line_start(const editor_t *ed, size_t position)
{
    while (position && ed->text[position - 1] != '\n')
        position--;
    return position;
}

static size_t line_end(const editor_t *ed, size_t position)
{
    while (position < ed->length && ed->text[position] != '\n')
        position++;
    return position;
}

static size_t current_column(const editor_t *ed)
{
    size_t column = 0;
    for (size_t i = line_start(ed, ed->cursor); i < ed->cursor;) {
        unsigned char c = ed->text[i];
        if (c == '\t') {
            column = (column + 8) & ~(size_t)7;
            i++;
            continue;
        }
        uint32_t cp;
        size_t step = os_utf8_decode((const unsigned char *)ed->text + i, ed->cursor - i, &cp);
        if (!step) {
            step = 1;
            cp = 0xfffd;
        }
        int width = os_char_width(cp);
        if (width > 0)
            column += (size_t)width;
        i += step;
    }
    return column;
}

static void move_horizontal(editor_t *ed, int direction)
{
    if (direction < 0 && ed->cursor > line_start(ed, ed->cursor))
        ed->cursor = os_utf8_prev(ed->text, ed->cursor);
    if (direction > 0 && ed->cursor < line_end(ed, ed->cursor)) {
        size_t step = os_utf8_decode((const unsigned char *)ed->text + ed->cursor,
                                     line_end(ed, ed->cursor) - ed->cursor, NULL);
        ed->cursor += step ? step : 1;
    }
    ed->goal_column = current_column(ed);
}

static void move_vertical(editor_t *ed, int direction)
{
    size_t start = line_start(ed, ed->cursor);
    size_t end = line_end(ed, ed->cursor);
    if (direction > 0) {
        if (end == ed->length)
            return;
        start = end + 1;
        end = line_end(ed, start);
    } else {
        if (!start)
            return;
        end = start - 1;
        start = line_start(ed, end);
    }
    size_t column = 0, pos = start;
    while (pos < end) {
        uint32_t cp;
        size_t step = os_utf8_decode((const unsigned char *)ed->text + pos, end - pos, &cp);
        if (!step) {
            step = 1;
            cp = 0xfffd;
        }
        int width = ed->text[pos] == '\t' ? (int)(8 - column % 8) : os_char_width(cp);
        if (width < 0)
            width = 1;
        if (column + (size_t)width > ed->goal_column)
            break;
        column += (size_t)width;
        pos += step;
    }
    ed->cursor = pos;
}

static int insert_bytes(editor_t *ed, const char *bytes, size_t count)
{
    if (count > SIZE_MAX - ed->length - 1 || reserve(ed, ed->length + count + 1))
        return -1;
    memmove(ed->text + ed->cursor + count, ed->text + ed->cursor, ed->length - ed->cursor + 1);
    memcpy(ed->text + ed->cursor, bytes, count);
    ed->cursor += count;
    ed->length += count;
    ed->dirty = 1;
    ed->goal_column = current_column(ed);
    return 0;
}

static int insert_char(editor_t *ed, char c)
{
    return insert_bytes(ed, &c, 1);
}

static void remove_char(editor_t *ed, size_t position)
{
    size_t step =
        os_utf8_decode((const unsigned char *)ed->text + position, ed->length - position, NULL);
    if (!step)
        step = 1;
    memmove(ed->text + position, ed->text + position + step, ed->length - position - step + 1);
    ed->length -= step;
    ed->text[ed->length] = 0;
    ed->dirty = 1;
    ed->goal_column = current_column(ed);
}

static int save_file(editor_t *ed)
{
    int fd = open(ed->path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0)
        return -1;
    size_t done = 0;
    while (done < ed->length) {
        size_t chunk = ed->length - done;
        if (chunk > 4096)
            chunk = 4096;
        if (u_write_all(fd, ed->text + done, chunk) != (ssize_t)chunk) {
            close(fd);
            return -1;
        }
        done += chunk;
    }
    if (close(fd) || sync())
        return -1;
    ed->dirty = 0;
    return 0;
}

static int display_append(editor_t *ed, const char *data, size_t length)
{
    if (length > ed->display_capacity - ed->display_length)
        return -1;
    memcpy(ed->display + ed->display_length, data, length);
    ed->display_length += length;
    return 0;
}

static int display_string(editor_t *ed, const char *text)
{
    return display_append(ed, text, strlen(text));
}

static int refresh_size(editor_t *ed)
{
    tty_size_t size;
    if (tty_getsize(0, &size) || size.rows < 2 || size.columns < 2)
        return -1;
    if (ed->rows == size.rows && ed->columns == size.columns)
        return 0;
    size_t capacity = (size_t)size.rows * ((size_t)size.columns * 4 + 32) + 256;
    if (capacity > DISPLAY_LIMIT)
        return -1;
    char *display = realloc(ed->display, capacity);
    if (!display)
        return -1;
    ed->display = display;
    ed->display_capacity = capacity;
    ed->rows = size.rows;
    ed->columns = size.columns;
    ed->first_draw = 1;
    return 0;
}

static int redraw(editor_t *ed)
{
    if (refresh_size(ed))
        return -1;
    size_t line = 0;
    for (size_t i = 0; i < ed->cursor; i++)
        if (ed->text[i] == '\n')
            line++;
    size_t column = current_column(ed);
    unsigned int body_rows = ed->rows - 1;
    if (line < ed->top_line)
        ed->top_line = line;
    if (line >= ed->top_line + body_rows)
        ed->top_line = line - body_rows + 1;
    if (column < ed->left_column)
        ed->left_column = column;
    if (column >= ed->left_column + ed->columns)
        ed->left_column = column;

    ed->display_length = 0;
    if (ed->first_draw) {
        if (display_string(ed, "\033[2J\033[?25h"))
            return -1;
        ed->first_draw = 0;
    }
    size_t start = 0;
    for (size_t n = 0; n < ed->top_line && start <= ed->length; n++) {
        size_t end = line_end(ed, start);
        start = end < ed->length ? end + 1 : ed->length + 1;
    }
    char sequence[40];
    for (unsigned int row = 0; row < body_rows; row++) {
        u_format(sequence, sizeof(sequence), "\033[%u;1H\033[2K", row + 1);
        if (display_string(ed, sequence))
            return -1;
        if (start > ed->length) {
            if (display_string(ed, "~"))
                return -1;
            continue;
        }
        size_t end = line_end(ed, start);
        size_t logical = 0;
        for (size_t i = start; i < end;) {
            uint32_t cp;
            size_t step = os_utf8_decode((const unsigned char *)ed->text + i, end - i, &cp);
            if (!step) {
                step = 1;
                cp = 0xfffd;
            }
            int width = ed->text[i] == '\t' ? (int)(8 - logical % 8) : os_char_width(cp);
            if (width < 0)
                width = 1;
            if (logical + (size_t)width <= ed->left_column) {
                logical += (size_t)width;
                i += step;
                continue;
            }
            if (logical < ed->left_column) {
                /* A two-column glyph may straddle the scroll boundary.
                 * Show its remaining cell as blank, preserving the columns
                 * used by the following glyphs and the editor cursor. */
                if (display_append(ed, " ", 1))
                    return -1;
                logical += (size_t)width;
                i += step;
                continue;
            }
            if (logical >= ed->left_column + ed->columns ||
                logical + (size_t)width > ed->left_column + ed->columns)
                break;
            if (ed->text[i] == '\t') {
                for (int space = 0; space < width; space++)
                    if (display_append(ed, " ", 1))
                        return -1;
            } else if (cp == 0xfffd || cp < 32 || cp == 127) {
                if (display_append(ed, "?", 1))
                    return -1;
            } else if (display_append(ed, ed->text + i, step))
                return -1;
            logical += (size_t)width;
            i += step;
        }
        start = end < ed->length ? end + 1 : ed->length + 1;
    }
    u_format(sequence, sizeof(sequence), "\033[%u;1H\033[2K", ed->rows);
    if (display_string(ed, sequence))
        return -1;
    char status[192];
    if (ed->mode == MODE_COMMAND)
        u_format(status, sizeof(status), ":%s", ed->command);
    else if (ed->message[0])
        u_format(status, sizeof(status), "%s", ed->message);
    else
        u_format(status, sizeof(status), "%s  %s  %u:%u",
                 ed->mode == MODE_INSERT ? "-- INSERT --" : "-- NORMAL --",
                 ed->dirty ? "[modified]" : "[saved]", (unsigned int)line + 1,
                 (unsigned int)column + 1);
    size_t status_length = strlen(status);
    if (status_length > ed->columns)
        status_length = ed->columns;
    if (display_append(ed, status, status_length))
        return -1;
    unsigned int cursor_row =
        ed->mode == MODE_COMMAND ? ed->rows : (unsigned int)(line - ed->top_line + 1);
    unsigned int cursor_column = ed->mode == MODE_COMMAND
                                     ? (unsigned int)ed->command_length + 2
                                     : (unsigned int)(column - ed->left_column + 1);
    if (cursor_column > ed->columns)
        cursor_column = ed->columns;
    u_format(sequence, sizeof(sequence), "\033[%u;%uH", cursor_row, cursor_column);
    if (display_string(ed, sequence))
        return -1;
    return u_write_all(1, ed->display, ed->display_length) == (ssize_t)ed->display_length ? 0 : -1;
}

static void execute_command(editor_t *ed)
{
    ed->command[ed->command_length] = 0;
    if (strcmp(ed->command, "q") == 0) {
        if (ed->dirty)
            message(ed, "No write since last change (:q! to quit)");
        else
            ed->running = 0;
    } else if (strcmp(ed->command, "q!") == 0) {
        ed->running = 0;
    } else if (strcmp(ed->command, "w") == 0 || strcmp(ed->command, "wq") == 0) {
        if (save_file(ed))
            message(ed, "write failed; buffer remains modified");
        else {
            message(ed, "written");
            if (ed->command[1] == 'q')
                ed->running = 0;
        }
    } else {
        message(ed, "unknown command");
    }
    ed->mode = MODE_NORMAL;
    ed->command_length = 0;
    ed->command[0] = 0;
}

static int input_byte(editor_t *ed)
{
    if (ed->pending_byte >= 0) {
        int c = ed->pending_byte;
        ed->pending_byte = -1;
        return c;
    }
    unsigned char c;
    ssize_t n = read(0, (char *)&c, 1);
    return n == 1 ? c : n < 0 ? (int)n : -1;
}

static int escaped_byte(editor_t *ed)
{
    os_pollfd_t input = {.fd = 0, .events = OS_POLLIN};
    int ready = os_poll(&input, 1, ESCAPE_WAIT_MS);
    if (ready <= 0)
        return ready < 0 ? ready : -1;
    if (!(input.revents & OS_POLLIN))
        return -1;
    return input_byte(ed);
}

static int read_key(editor_t *ed)
{
    int c = input_byte(ed);
    if (c != 0x1b)
        return c;
    int next = escaped_byte(ed);
    if (next == -1)
        return 0x1b;
    if (next < 0)
        return next;
    if (next != '[' && next != 'O') {
        ed->pending_byte = next;
        return 0x1b;
    }
    for (int i = 0; i < 12; i++) {
        c = escaped_byte(ed);
        if (c < 0)
            return c == -1 ? KEY_IGNORE : c;
        if (c >= 0x40 && c <= 0x7e) {
            if (c == 'A')
                return KEY_UP;
            if (c == 'B')
                return KEY_DOWN;
            if (c == 'C')
                return KEY_RIGHT;
            if (c == 'D')
                return KEY_LEFT;
            return KEY_IGNORE;
        }
    }
    return KEY_IGNORE;
}

static void handle_key(editor_t *ed, int c)
{
    if (c >= KEY_UP && c <= KEY_LEFT) {
        if (ed->mode != MODE_COMMAND) {
            if (c == KEY_UP)
                move_vertical(ed, -1);
            if (c == KEY_DOWN)
                move_vertical(ed, 1);
            if (c == KEY_RIGHT)
                move_horizontal(ed, 1);
            if (c == KEY_LEFT)
                move_horizontal(ed, -1);
        }
        return;
    }
    if (c == KEY_IGNORE)
        return;
    if (ed->mode == MODE_COMMAND) {
        if (c == 0x1b) {
            ed->mode = MODE_NORMAL;
            ed->command_length = 0;
            ed->command[0] = 0;
        } else if (c == '\n' || c == '\r') {
            execute_command(ed);
        } else if (c == 0x7f || c == '\b') {
            if (ed->command_length)
                ed->command[--ed->command_length] = 0;
            else
                ed->mode = MODE_NORMAL;
        } else if (c >= 32 && c <= 126) {
            if (ed->command_length + 1 < sizeof(ed->command)) {
                ed->command[ed->command_length++] = c;
                ed->command[ed->command_length] = 0;
            } else
                message(ed, "command too long");
        }
        return;
    }
    if (ed->mode == MODE_INSERT) {
        if (ed->utf8_length && c >= 0x80 && c <= 0xbf) {
            ed->utf8_input[ed->utf8_length++] = (unsigned char)c;
            if (ed->utf8_length == ed->utf8_expected) {
                if (os_utf8_decode(ed->utf8_input, ed->utf8_length, NULL) &&
                    insert_bytes(ed, (const char *)ed->utf8_input, ed->utf8_length))
                    message(ed, "out of memory");
                ed->utf8_length = ed->utf8_expected = 0;
            }
            return;
        }
        ed->utf8_length = ed->utf8_expected = 0;
        if (c >= 0xc2 && c <= 0xf4) {
            ed->utf8_input[0] = (unsigned char)c;
            ed->utf8_length = 1;
            ed->utf8_expected = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
            return;
        }
        if (c >= 0x80)
            return;
        if (c == 0x1b) {
            ed->mode = MODE_NORMAL;
            ed->goal_column = current_column(ed);
        } else if (c == 0x7f || c == '\b') {
            if (ed->cursor) {
                ed->cursor = os_utf8_prev(ed->text, ed->cursor);
                remove_char(ed, ed->cursor);
            }
        } else if (c == '\n' || c == '\r' || c == '\t' || c >= 32) {
            if (insert_char(ed, c == '\r' ? '\n' : c))
                message(ed, "out of memory");
            else
                ed->message[0] = 0;
        }
        return;
    }
    switch (c) {
        case 'h':
            move_horizontal(ed, -1);
            break;
        case 'l':
            move_horizontal(ed, 1);
            break;
        case 'j':
            move_vertical(ed, 1);
            break;
        case 'k':
            move_vertical(ed, -1);
            break;
        case 'i':
            ed->mode = MODE_INSERT;
            ed->message[0] = 0;
            break;
        case 'a':
            if (ed->cursor < ed->length && ed->text[ed->cursor] != '\n')
                move_horizontal(ed, 1);
            ed->goal_column = current_column(ed);
            ed->mode = MODE_INSERT;
            ed->message[0] = 0;
            break;
        case 'x':
            if (ed->cursor < ed->length && ed->text[ed->cursor] != '\n')
                remove_char(ed, ed->cursor);
            break;
        case ':':
            ed->mode = MODE_COMMAND;
            ed->command_length = 0;
            ed->command[0] = 0;
            ed->message[0] = 0;
            break;
        default:
            break;
    }
}

int main(char *argv[])
{
    if (!argv || !argv[0] || argv[1] || strlen(argv[0]) >= USER_PATH_MAX_BYTES) {
        dprintf(2, "usage: vi <file>\n");
        exit(2);
    }
    editor_t *ed = calloc(1, sizeof(*ed));
    if (!ed)
        exit(1);
    ed->path = malloc(strlen(argv[0]) + 1);
    if (!ed->path)
        exit(1);
    strcpy(ed->path, argv[0]);
    if (load_file(ed)) {
        dprintf(2, "vi: cannot read regular file: %s\n", ed->path);
        exit(1);
    }
    if (tty_getattr(0, &ed->saved_mode) || refresh_size(ed)) {
        dprintf(2, "vi: standard input is not a terminal\n");
        exit(1);
    }
    termios_t raw = ed->saved_mode;
    raw.c_lflag &= ~(ICANON | ECHO);
    if (tty_setattr(0, &raw))
        exit(1);
    if (signal(SIGWINCH, window_resized) == SIG_ERR) {
        tty_setattr(0, &ed->saved_mode);
        exit(1);
    }
    ed->running = 1;
    ed->first_draw = 1;
    ed->pending_byte = -1;
    while (ed->running) {
        resize_pending = 0;
        if (redraw(ed)) {
            if (resize_pending) {
                ed->first_draw = 1;
                continue;
            }
            break;
        }
        if (resize_pending)
            continue;
        int c = read_key(ed);
        if (c == OS_ERR_INTERRUPTED)
            continue;
        if (c < 0)
            break;
        handle_key(ed, c);
    }
    tty_setattr(0, &ed->saved_mode);
    static const char reset[] = "\033[2J\033[H\033[?25h";
    u_write_all(1, reset, sizeof(reset) - 1);
    exit(0);
}
