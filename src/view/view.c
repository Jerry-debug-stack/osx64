#include "view/view.h"
#include "const.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "multiboot.h"
#include "view/font.h"
#include "uutf8.h"
#include "uwidth.h"
#include "fs/fs.h"
#include "machine/uart.h"
#include "lib/timer.h"
#include <stdbool.h>

#define HARDWARE

#ifdef HARDWARE
    #define SCREEN_WIDTH  800
    #define SCREEN_HEIGHT 600
#else
    #define SCREEN_WIDTH  1280
    #define SCREEN_HEIGHT 720
#endif

#define CHAR_X 8
#define CHAR_Y 16
#define MAX_FRAMEBUFFER_PITCH 32768

typedef enum {
    SCREEN_UNCHANGED,
    SCREEN_CELL,
    SCREEN_ROW,
    SCREEN_TAIL,
    SCREEN_ALL,
} screen_damage_kind_t;

typedef struct {
    screen_damage_kind_t kind;
    uint16_t x, y;
} screen_damage_t;

void screen_get_text_size(uint16_t *columns, uint16_t *rows)
{
    *columns = SCREEN_WIDTH / CHAR_X;
    *rows = SCREEN_HEIGHT / CHAR_Y;
}

screen_t tty_screens[MAX_TTYS];

// 系统显存对应的屏幕（直接映射到显存）
screen_t system_screen;
int current_tty;

typedef struct {
    uint32_t magic, count, bytes, glyphs;
    uint32_t offset[65536];
    uint8_t data[];
} font_file_t;

static font_file_t *unicode_font;
static uint32_t unicode_font_bytes;

void screen_load_font(void)
{
    int fd = sys_open("/run/os/share/fonts/unifont-bmp.bin", O_RDONLY, 0);
    if (fd < 0) return;
    stat_t st;
    if (kernel_fstat(fd, &st) < 0 || !S_ISREG(st.mode) ||
        st.file_size < sizeof(font_file_t) || st.file_size > 4 * 1024 * 1024) {
        sys_close(fd);
        return;
    }
    font_file_t *font = kmalloc((uint32_t)st.file_size);
    if (!font) { sys_close(fd); return; }
    size_t done = 0;
    while (done < st.file_size) {
        ssize_t n = kernel_read(fd, (char *)font + done, st.file_size - done);
        if (n <= 0) break;
        done += (size_t)n;
    }
    sys_close(fd);
    bool valid = done == st.file_size && font->magic == 0x31424655u &&
                 font->count == 65536 && font->glyphs >= 40000 &&
                 font->bytes == st.file_size - sizeof(font_file_t);
    if (valid) {
        for (uint32_t cp = 0; cp < 65536; cp++) {
            uint32_t off = font->offset[cp];
            if (!off) continue;
            if (off > font->bytes) { valid = false; break; }
            uint32_t pos = off - 1;
            uint8_t width = font->data[pos];
            if ((width != 1 && width != 2) ||
                (uint64_t)pos + 1 + width * 16 > font->bytes) {
                valid = false;
                break;
            }
        }
    }
    if (!valid) { kfree(font); return; }
    unicode_font_bytes = font->bytes;
    __atomic_store_n(&unicode_font, font, __ATOMIC_RELEASE);
    wb_printf("[ FONT ] Unifont BMP loaded (%u glyphs)\n", font->glyphs);
}

static bool is_rgb888_layout(const uint8_t *fields)
{
    return fields[0] == 16 && fields[1] == 8 &&
           fields[2] == 8 && fields[3] == 8 &&
           fields[4] == 0 && fields[5] == 8;
}

void init_view(MULTIBOOT_INFO* info)
{
    const uint8_t *color_fields = (const uint8_t *)&info->framebuffer;
    // The spec starts RGB fields at byte 110; GRUB's aligned union uses byte 112.
    bool rgb888 = is_rgb888_layout(color_fields) ||
                  is_rgb888_layout(color_fields + 2);
    // The console uses 32-bit 8:8:8 RGB pixels in an 800x600 drawing area.
    if (!(info->flags & MULTIBOOT_INFO_FRAMEBUFFER_INFO) ||
        info->framebuffer_type != MULTIBOOT_FRAMEBUFFER_TYPE_RGB ||
        info->framebuffer_bpp != 32 ||
        info->framebuffer_width < SCREEN_WIDTH ||
        info->framebuffer_height < SCREEN_HEIGHT ||
        info->framebuffer_pitch < (uint64_t)info->framebuffer_width * 4 ||
        info->framebuffer_pitch > MAX_FRAMEBUFFER_PITCH ||
        info->framebuffer_pitch % 4 || !rgb888) {
        char details[256];
        uint32_t written = sprintf(details,
            "[ VIDEO ] flags=%#x type=%u bpp=%u width=%u height=%u pitch=%u colors=%u,%u,%u,%u,%u,%u,%u,%u\n",
            sizeof(details), info->flags, info->framebuffer_type, info->framebuffer_bpp,
            info->framebuffer_width, info->framebuffer_height, info->framebuffer_pitch,
            color_fields[0], color_fields[1], color_fields[2], color_fields[3],
            color_fields[4], color_fields[5], color_fields[6], color_fields[7]);
        uart_write(details, written);
        static const char message[] = "[ PANIC ] unsupported Multiboot framebuffer mode\n";
        uart_write(message, sizeof(message) - 1);
        halt();
    }
    size_t mapped_size = (SCREEN_HEIGHT - 1) * (size_t)info->framebuffer_pitch +
                         SCREEN_WIDTH * sizeof(uint32_t);
    if (!info->framebuffer_addr || info->framebuffer_addr > UINT64_MAX - mapped_size) {
        static const char message[] = "[ PANIC ] invalid framebuffer address\n";
        uart_write(message, sizeof(message) - 1);
        halt();
    }
    // 初始化系统显存屏幕
    system_screen.vbuffer = (uint32_t*)io_remap(info->framebuffer_addr, mapped_size);
    if (!system_screen.vbuffer) {
        static const char message[] = "[ PANIC ] framebuffer mapping failed\n";
        uart_write(message, sizeof(message) - 1);
        halt();
    }
    system_screen.stride_pixels = info->framebuffer_pitch / 4;
    system_screen.disp_c_x = 0;
    system_screen.disp_c_y = 0;
    system_screen.saved_c_x = 0;
    system_screen.saved_c_y = 0;
    system_screen.saved_cursor_valid = false;
    system_screen.disp_position = 0;
    system_screen.csi_state = 0;
    /* Local VGA has no terminal emulator to draw a cursor.  Keep the
     * hardware cursor overlay on by default; SSH and serial terminals draw
     * their own cursor. */
    system_screen.cursor_visible = true;
    system_screen.cursor_blink_on = true;
    system_screen.cursor_block = false;
    system_screen.cursor_drawn = false;
    spin_lock_init(&system_screen.lock);

    // 初始化每个终端屏幕，分配缓冲区
    for (int i = 0; i < MAX_TTYS; i++) {
        screen_t *scr = &tty_screens[i];
        scr->vbuffer = kmalloc(SCREEN_WIDTH * SCREEN_HEIGHT * 4);
        if (!scr->vbuffer) {
            static const char message[] = "[ PANIC ] terminal framebuffer allocation failed\n";
            uart_write(message, sizeof(message) - 1);
            halt();
        }
        scr->stride_pixels = SCREEN_WIDTH;
        memset(scr->vbuffer, 0, SCREEN_WIDTH * SCREEN_HEIGHT * 4); // 清黑屏
        scr->disp_c_x = 0;
        scr->disp_c_y = 0;
        scr->saved_c_x = 0;
        scr->saved_c_y = 0;
        scr->saved_cursor_valid = false;
        scr->disp_position = 0;
        scr->csi_state = 0;
        scr->cursor_visible = true;
        scr->cursor_blink_on = true;
        scr->cursor_block = false;
        scr->cursor_drawn = false;
        spin_lock_init(&scr->lock);
    }
    __atomic_store_n(&current_tty, 0, __ATOMIC_RELAXED);
}

static void print_rect(screen_t *scr, uint32_t position, uint16_t x_size, uint16_t y_size, uint32_t color)
{
    for (uint32_t i = 0; i < y_size; i++) {
        for (uint32_t j = 0; j < x_size; j++) {
            scr->vbuffer[position + i * scr->stride_pixels + j] = color;
        }
    }
}

static void set_position(screen_t *scr, uint16_t x_char, uint16_t y_char)
{
    scr->disp_c_x = x_char;
    scr->disp_c_y = y_char;
    scr->disp_position = y_char * CHAR_Y * scr->stride_pixels + x_char * CHAR_X;
}

static void screen_clear(screen_t *scr, uint32_t color_back)
{
    memset(scr->cell_width, 0, sizeof(scr->cell_width));
    for (uint32_t y = 0; y < SCREEN_HEIGHT; y++) {
        uint32_t *row = scr->vbuffer + y * scr->stride_pixels;
        if (!color_back)
            memset(row, 0, SCREEN_WIDTH * sizeof(uint32_t));
        else
            for (uint32_t x = 0; x < SCREEN_WIDTH; x++)
                row[x] = color_back;
    }
}

static void screen_moveup(screen_t *scr)
{
    memmove(scr->cell_width[0], scr->cell_width[1],
            (VIEW_ROWS - 1) * VIEW_COLUMNS);
    memset(scr->cell_width[VIEW_ROWS - 1], 0, VIEW_COLUMNS);
    const uint32_t last_line_y = (SCREEN_HEIGHT / CHAR_Y - 1) * CHAR_Y;
    for (uint32_t y = 0; y < last_line_y; y++) {
        uint32_t *dst = scr->vbuffer + y * scr->stride_pixels;
        const uint32_t *src = scr->vbuffer + (y + CHAR_Y) * scr->stride_pixels;
        for (uint32_t x = 0; x < SCREEN_WIDTH; x++)
            dst[x] = src[x];
    }
    for (uint32_t y = last_line_y; y < SCREEN_HEIGHT; y++)
        memset(scr->vbuffer + y * scr->stride_pixels, 0,
               SCREEN_WIDTH * sizeof(uint32_t));
}

static bool next_line(screen_t *scr)
{
    scr->disp_c_x = 0;
    scr->disp_c_y++;
    if (scr->disp_c_y >= (SCREEN_HEIGHT / CHAR_Y)) {
        set_position(scr, 0, (SCREEN_HEIGHT / CHAR_Y) - 1);
        screen_moveup(scr);
        return true;
    } else {
        scr->disp_position = scr->disp_c_y * CHAR_Y * scr->stride_pixels;
    }
    return false;
}

static bool move_to_next_pos(screen_t *scr)
{
    scr->disp_c_x++;
    if (scr->disp_c_x >= (SCREEN_WIDTH / CHAR_X)) {
        return next_line(scr);
    } else {
        scr->disp_position += CHAR_X;
    }
    return false;
}

static void back_space(screen_t *scr)
{
    if (scr->disp_c_x == 0 && scr->disp_c_y == 0)
        return;
    if (scr->disp_c_x == 0) {
        scr->disp_c_y--;
        scr->disp_c_x = (SCREEN_WIDTH / CHAR_X) - 1;
    } else {
        scr->disp_c_x--;
    }
    scr->disp_position = scr->disp_c_y * CHAR_Y * scr->stride_pixels +
                         scr->disp_c_x * CHAR_X;
}

static void erase_cell(screen_t *scr, uint16_t x, uint16_t y,
                       uint32_t color_back)
{
    uint8_t kind = scr->cell_width[y][x];
    uint16_t left = kind == 3 && x ? x - 1 : x;
    uint16_t width = scr->cell_width[y][left] == 2 ? 2 : 1;
    for (uint16_t i = 0; i < width; i++) {
        scr->cell_width[y][left + i] = 0;
        print_rect(scr, y * CHAR_Y * scr->stride_pixels +
                   (left + i) * CHAR_X, CHAR_X, CHAR_Y, color_back);
    }
}

static void repair_wide_row(screen_t *scr, uint16_t y, uint32_t color_back)
{
    for (uint16_t x = 0; x < VIEW_COLUMNS; x++) {
        uint8_t kind = scr->cell_width[y][x];
        if ((kind == 2 && (x + 1 == VIEW_COLUMNS ||
                           scr->cell_width[y][x + 1] != 3)) ||
            (kind == 3 && (x == 0 || scr->cell_width[y][x - 1] != 2))) {
            scr->cell_width[y][x] = 0;
            print_rect(scr, y * CHAR_Y * scr->stride_pixels + x * CHAR_X,
                       CHAR_X, CHAR_Y, color_back);
        }
    }
}

static bool print_char(screen_t *scr, uint32_t ch, uint32_t color_back, uint32_t color_fore)
{
    if (ch == BACK_SPACE) {
        back_space(scr);
        erase_cell(scr, scr->disp_c_x, scr->disp_c_y, color_back);
        return false;
    } else if (ch == NEXT_LINE) {
        return next_line(scr);
    } else if (ch == '\r') {
        set_position(scr, 0, scr->disp_c_y);
        return false;
    } else if (ch == NEXT_PAGE) {
        screen_clear(scr, color_back);
        set_position(scr, 0, 0);
        return false;
    } else {
        int width = os_char_width(ch);
        if (width < 1) return false;
        bool scrolled = false;
        if (width == 2 && scr->disp_c_x == VIEW_COLUMNS - 1)
            scrolled = next_line(scr);
        uint16_t x = scr->disp_c_x, y = scr->disp_c_y;
        erase_cell(scr, x, y, color_back);
        if (width == 2) erase_cell(scr, x + 1, y, color_back);
        const uint8_t *glyph = NULL;
        int glyph_width = 1;
        font_file_t *font = __atomic_load_n(&unicode_font, __ATOMIC_ACQUIRE);
        if (ch >= 127 && ch < 65536 && font) {
            uint32_t off = font->offset[ch];
            if (off && off <= unicode_font_bytes) {
                glyph = font->data + off;
                glyph_width = font->data[off - 1];
            }
        }
        uint8_t fallback = ch < sizeof(font_ascii) / sizeof(font_ascii[0]) ?
                           (uint8_t)ch : '?';
        for (uint8_t i = 0; i < CHAR_Y; i++) {
            uint16_t bits = glyph ?
                (glyph_width == 2 ? ((uint16_t)glyph[2 * i] << 8) |
                                    glyph[2 * i + 1] :
                                    (uint16_t)glyph[i] << 8) :
                (uint16_t)font_ascii[fallback][i] << 8;
            for (uint8_t j = 0; j < width * CHAR_X; j++) {
                bool on = (bits >> (15 - j)) & 1;
                scr->vbuffer[scr->disp_position + i * scr->stride_pixels + j] =
                    on ? color_fore : color_back;
            }
        }
        scr->cell_width[y][x] = width;
        if (width == 2) scr->cell_width[y][x + 1] = 3;
        for (int i = 0; i < width; i++)
            scrolled |= move_to_next_pos(scr);
        return scrolled;
    }
}

static bool screen_feed(screen_t *scr, uint32_t ch,
                        uint32_t color_back, uint32_t color_fore,
                        screen_damage_t *damage)
{
    *damage = (screen_damage_t){ .kind = SCREEN_UNCHANGED };
    if (scr->csi_state == 1) {
        scr->csi_state = 0;
        if (ch == '[') {
            scr->csi_state = 2;
            scr->csi_index = 0;
            scr->csi_length = 0;
            scr->csi_param[0] = scr->csi_param[1] = 0;
            scr->csi_has_digit[0] = scr->csi_has_digit[1] = false;
            scr->csi_private = false;
            return false;
        }
        if (ch == '7') {
            scr->saved_c_x = scr->disp_c_x;
            scr->saved_c_y = scr->disp_c_y;
            scr->saved_cursor_valid = true;
            return false;
        }
        if (ch == '8') {
            if (scr->saved_cursor_valid)
                set_position(scr, scr->saved_c_x, scr->saved_c_y);
            return false;
        }
        /* An unknown ESC sequence is discarded; the following byte is text. */
    } else if (scr->csi_state == 3) {
        if (ch == 0x1b)
            scr->csi_state = 1;
        else if ((ch >= 0x40 && ch <= 0x7e) || ++scr->csi_length > 16)
            scr->csi_state = 0;
        return false;
    } else if (scr->csi_state == 2) {
        if (ch == 0x1b) {
            scr->csi_state = 1;
            return false;
        }
        if (++scr->csi_length > 16) {
            scr->csi_state = 0;
            return false;
        }
        if (ch == '?' && !scr->csi_private && !scr->csi_has_digit[0] &&
            !scr->csi_index) {
            scr->csi_private = true;
            return false;
        }
        if (ch >= '0' && ch <= '9') {
            uint16_t *param = &scr->csi_param[scr->csi_index];
            if (*param > 999)
                *param = 9999;
            else
                *param = *param * 10 + (ch - '0');
            scr->csi_has_digit[scr->csi_index] = true;
            return false;
        }
        if (ch == ';' && !scr->csi_index) {
            scr->csi_index = 1;
            return false;
        }
        /* DECSCUSR and several other CSI sequences use an intermediate
         * space (for example CSI 2 SP q).  It is not an incomplete private
         * marker; ignore it and keep collecting the final byte. */
        if (ch == ' ') return false;
        if (ch < 0x40) {
            scr->csi_state = 3;
            return false;
        }
        scr->csi_state = 0;
        if (scr->csi_private) {
            if (scr->csi_param[0] == 25 && (ch == 'h' || ch == 'l'))
                scr->cursor_visible = ch == 'h';
            return false;
        }
        if (ch == 's') {
            scr->saved_c_x = scr->disp_c_x;
            scr->saved_c_y = scr->disp_c_y;
            scr->saved_cursor_valid = true;
            return false;
        }
        if (ch == 'u') {
            if (scr->saved_cursor_valid)
                set_position(scr, scr->saved_c_x, scr->saved_c_y);
            return false;
        }
        if (ch == 'q') {
            if (scr->csi_param[0] == 2) scr->cursor_block = true;
            else if (scr->csi_param[0] == 4) scr->cursor_block = false;
            return false;
        }
        if (ch == 'H' || ch == 'f') {
            uint16_t row = scr->csi_has_digit[0] ? scr->csi_param[0] : 1;
            uint16_t col = scr->csi_has_digit[1] ? scr->csi_param[1] : 1;
            if (!row) row = 1;
            if (!col) col = 1;
            if (row > SCREEN_HEIGHT / CHAR_Y) row = SCREEN_HEIGHT / CHAR_Y;
            if (col > SCREEN_WIDTH / CHAR_X) col = SCREEN_WIDTH / CHAR_X;
            set_position(scr, col - 1, row - 1);
        } else if (ch == 'A' || ch == 'B' || ch == 'C' || ch == 'D' ||
                   ch == 'G') {
            uint16_t steps = scr->csi_param[0] ? scr->csi_param[0] : 1;
            uint16_t row = scr->disp_c_y;
            uint16_t col = scr->disp_c_x;
            if (ch == 'A')
                row = steps > row ? 0 : row - steps;
            else if (ch == 'B')
                row = steps > SCREEN_HEIGHT / CHAR_Y - 1 - row ?
                      SCREEN_HEIGHT / CHAR_Y - 1 : row + steps;
            else if (ch == 'C')
                col = steps > SCREEN_WIDTH / CHAR_X - 1 - col ?
                      SCREEN_WIDTH / CHAR_X - 1 : col + steps;
            else if (ch == 'D')
                col = steps > col ? 0 : col - steps;
            else
                col = steps > SCREEN_WIDTH / CHAR_X ?
                      SCREEN_WIDTH / CHAR_X - 1 : steps - 1;
            set_position(scr, col, row);
        } else if (ch == '@' || ch == 'P') {
            uint16_t columns = SCREEN_WIDTH / CHAR_X;
            uint16_t count = scr->csi_param[0] ? scr->csi_param[0] : 1;
            uint16_t x = scr->disp_c_x;
            uint16_t y = scr->disp_c_y;
            if (count > columns - x) count = columns - x;
            uint8_t *cells = scr->cell_width[y];
            if (ch == '@') {
                memmove(cells + x + count, cells + x, columns - x - count);
                memset(cells + x, 0, count);
            } else {
                memmove(cells + x, cells + x + count, columns - x - count);
                memset(cells + columns - count, 0, count);
            }
            uint32_t row = y * CHAR_Y * scr->stride_pixels;
            for (uint16_t i = 0; i < CHAR_Y; i++) {
                uint32_t base = row + i * scr->stride_pixels;
                if (ch == '@') {
                    for (uint16_t col = columns; col-- > x + count;)
                        memmove(scr->vbuffer + base + col * CHAR_X,
                                scr->vbuffer + base + (col - count) * CHAR_X,
                                CHAR_X * sizeof(uint32_t));
                    print_rect(scr, base + x * CHAR_X,
                               count * CHAR_X, 1, color_back);
                } else {
                    for (uint16_t col = x; col + count < columns; col++)
                        memmove(scr->vbuffer + base + col * CHAR_X,
                                scr->vbuffer + base + (col + count) * CHAR_X,
                                CHAR_X * sizeof(uint32_t));
                    print_rect(scr, base + (columns - count) * CHAR_X,
                               count * CHAR_X, 1, color_back);
                }
            }
            repair_wide_row(scr, y, color_back);
            *damage = (screen_damage_t){ SCREEN_ROW, 0, y };
        } else if (ch == 'J') {
            if (scr->csi_param[0] == 2) {
                screen_clear(scr, color_back);
                damage->kind = SCREEN_ALL;
            } else if (scr->csi_param[0] == 0) {
                uint16_t columns = SCREEN_WIDTH / CHAR_X;
                uint16_t rows = SCREEN_HEIGHT / CHAR_Y;
                uint16_t row = scr->disp_c_y;
                if (scr->cell_width[row][scr->disp_c_x] == 3)
                    erase_cell(scr, scr->disp_c_x, row, color_back);
                memset(scr->cell_width[row] + scr->disp_c_x, 0,
                       columns - scr->disp_c_x);
                for (uint16_t y = row + 1; y < rows; y++)
                    memset(scr->cell_width[y], 0, columns);
                *damage = (screen_damage_t){ SCREEN_TAIL, scr->disp_c_x, row };
                print_rect(scr, row * CHAR_Y * scr->stride_pixels +
                           scr->disp_c_x * CHAR_X,
                           (columns - scr->disp_c_x) * CHAR_X,
                           CHAR_Y, color_back);
                for (uint16_t y = row + 1; y < rows; y++)
                    print_rect(scr, y * CHAR_Y * scr->stride_pixels,
                               SCREEN_WIDTH, CHAR_Y, color_back);
            }
        } else if (ch == 'K') {
            uint16_t row = scr->disp_c_y;
            uint16_t start = scr->csi_param[0] == 2 ? 0 : scr->disp_c_x;
            if (scr->cell_width[row][start] == 3)
                erase_cell(scr, start, row, color_back);
            if (scr->csi_param[0] == 0 || scr->csi_param[0] == 2)
                memset(scr->cell_width[row] + start, 0,
                       VIEW_COLUMNS - start);
            if (scr->csi_param[0] == 0 || scr->csi_param[0] == 2)
                print_rect(scr, row * CHAR_Y * scr->stride_pixels + start * CHAR_X,
                           SCREEN_WIDTH - start * CHAR_X, CHAR_Y, color_back);
            if (scr->csi_param[0] == 0 || scr->csi_param[0] == 2)
                *damage = (screen_damage_t){ SCREEN_ROW, 0, row };
        }
        return false;
    }
    if (ch == 0x1b) {
        scr->csi_state = 1;
        return false;
    }
    uint16_t x = scr->disp_c_x, y = scr->disp_c_y;
    bool wide_before = scr->cell_width[y][x] >= 2;
    bool scrolled = print_char(scr, ch, color_back, color_fore);
    if (scrolled || ch == NEXT_PAGE)
        damage->kind = SCREEN_ALL;
    else if (ch == BACK_SPACE)
        *damage = (screen_damage_t){ SCREEN_ROW, 0, scr->disp_c_y };
    else if (ch != NEXT_LINE && ch != '\r')
        *damage = (screen_damage_t){ ch >= 127 || wide_before ? SCREEN_ROW :
                                     SCREEN_CELL, x, y };
    if (ch >= 127 && x == VIEW_COLUMNS - 1)
        damage->kind = SCREEN_ALL;
    return scrolled;
}

/* The framebuffer is a write-only rendering target.  Parse control bytes
 * once into the RAM TTY, then copy only the pixels changed by that byte. */
static void screen_copy_rect(screen_t *dst, const screen_t *src,
                             uint32_t x, uint32_t y, uint32_t width,
                             uint32_t height)
{
    for (uint32_t row = y; row < y + height; row++) {
        uint32_t *dst_row = dst->vbuffer + row * dst->stride_pixels + x;
        const uint32_t *src_row = src->vbuffer + row * src->stride_pixels + x;
        for (uint32_t col = 0; col < width; col++)
            dst_row[col] = src_row[col];
    }
}

static void screen_copy_damage(screen_t *dst, const screen_t *src,
                               screen_damage_t damage)
{
    if (damage.kind == SCREEN_CELL) {
        screen_copy_rect(dst, src, damage.x * CHAR_X, damage.y * CHAR_Y,
                         CHAR_X, CHAR_Y);
    } else if (damage.kind == SCREEN_ROW) {
        screen_copy_rect(dst, src, 0, damage.y * CHAR_Y,
                         SCREEN_WIDTH, CHAR_Y);
    } else if (damage.kind == SCREEN_TAIL) {
        uint32_t x = damage.x * CHAR_X, y = damage.y * CHAR_Y;
        screen_copy_rect(dst, src, x, y, SCREEN_WIDTH - x, CHAR_Y);
        if (y + CHAR_Y < SCREEN_HEIGHT)
            screen_copy_rect(dst, src, 0, y + CHAR_Y, SCREEN_WIDTH,
                             SCREEN_HEIGHT - y - CHAR_Y);
    }
}

static void screen_copy_state(screen_t *dst, const screen_t *src)
{
    set_position(dst, src->disp_c_x, src->disp_c_y);
    dst->saved_c_x = src->saved_c_x;
    dst->saved_c_y = src->saved_c_y;
    dst->saved_cursor_valid = src->saved_cursor_valid;
    dst->csi_param[0] = src->csi_param[0];
    dst->csi_param[1] = src->csi_param[1];
    dst->csi_state = src->csi_state;
    dst->csi_index = src->csi_index;
    dst->csi_length = src->csi_length;
    dst->csi_has_digit[0] = src->csi_has_digit[0];
    dst->csi_has_digit[1] = src->csi_has_digit[1];
    dst->csi_private = src->csi_private;
    dst->cursor_visible = src->cursor_visible;
    dst->cursor_blink_on = src->cursor_blink_on;
    dst->cursor_block = src->cursor_block;
}

static void screen_copy(screen_t *dst, const screen_t *src)
{
    screen_copy_rect(dst, src, 0, 0, SCREEN_WIDTH, SCREEN_HEIGHT);
    screen_copy_state(dst, src);
}

/* The cursor belongs to the visible framebuffer, never the RAM text copy. */
static void screen_cursor_overlay(screen_t *dst, const screen_t *src)
{
    uint32_t start = src->cursor_block ? 0 : CHAR_Y - 2;
    uint32_t rows = src->cursor_block ? CHAR_Y : 2;
    uint32_t dst_position = dst->disp_position + start * dst->stride_pixels;
    uint32_t src_position = src->disp_position + start * src->stride_pixels;
    for (uint32_t y = 0; y < rows; y++)
        for (uint32_t x = 0; x < CHAR_X; x++)
            dst->vbuffer[dst_position + y * dst->stride_pixels + x] =
                src->vbuffer[src_position + y * src->stride_pixels + x] ^
                0x00ffffff;
    dst->cursor_drawn = true;
}

static void screen_cursor_restore(screen_t *dst, const screen_t *src)
{
    if (!dst->cursor_drawn)
        return;
    uint32_t row = dst->disp_c_y * CHAR_Y;
    uint32_t col = dst->disp_c_x * CHAR_X;
    for (uint32_t y = 0; y < CHAR_Y; y++)
        for (uint32_t x = 0; x < CHAR_X; x++)
            dst->vbuffer[(row + y) * dst->stride_pixels + col + x] =
                src->vbuffer[(row + y) * src->stride_pixels + col + x];
    dst->cursor_drawn = false;
}

static uint64_t cursor_blink_deadline_ns;

void screen_cursor_tick(void)
{
    uint64_t now = hpet_time_ns();
    if (!cursor_blink_deadline_ns) {
        cursor_blink_deadline_ns = now + 500000000ULL;
        return;
    }
    if (now < cursor_blink_deadline_ns) return;
    cursor_blink_deadline_ns = now + 500000000ULL;

    int idx = __atomic_load_n(&current_tty, __ATOMIC_ACQUIRE);
    screen_t *scr = &tty_screens[idx];
    spin_lock(&scr->lock);
    spin_lock(&system_screen.lock);
    if (system_screen.cursor_drawn)
        screen_cursor_restore(&system_screen, scr);
    scr->cursor_blink_on = !scr->cursor_blink_on;
    if (scr->cursor_visible && scr->cursor_blink_on)
        screen_cursor_overlay(&system_screen, scr);
    spin_unlock(&system_screen.lock);
    spin_unlock(&scr->lock);
}

void screen_print(screen_t *scr, const char *str, uint32_t color_back, uint32_t color_fore)
{
    if (scr == &system_screen)
        scr = &tty_screens[__atomic_load_n(&current_tty, __ATOMIC_ACQUIRE)];
    spin_lock(&scr->lock);
    // All terminal output is kept in RAM. Serialize the active TTY with
    // switching so the hardware framebuffer is only ever written, not read.
    spin_lock(&system_screen.lock);
    bool visible = scr == &tty_screens[__atomic_load_n(&current_tty, __ATOMIC_ACQUIRE)];
    bool needs_refresh = false;
    if (visible)
        screen_cursor_restore(&system_screen, scr);
    uint32_t i = 0;
    while (str[i] != 0) {
        uint8_t byte = (uint8_t)str[i++];
        uint32_t cps[2];
        unsigned int count = 0;
        if (scr->utf8_expected) {
            if ((byte & 0xc0) == 0x80) {
                scr->utf8_bytes[scr->utf8_length++] = byte;
                if (scr->utf8_length == scr->utf8_expected) {
                    uint32_t cp;
                    cps[count++] = os_utf8_decode(scr->utf8_bytes,
                        scr->utf8_expected, &cp) ? cp : 0xfffd;
                    scr->utf8_expected = scr->utf8_length = 0;
                }
                if (!count) continue;
            } else {
                cps[count++] = 0xfffd;
                scr->utf8_expected = scr->utf8_length = 0;
            }
        }
        if (!count || (count == 1 && cps[0] == 0xfffd &&
                       (byte & 0xc0) != 0x80)) {
            if (byte < 0x80) cps[count++] = byte;
            else if ((byte >= 0xc2 && byte <= 0xdf) ||
                     (byte >= 0xe0 && byte <= 0xef) ||
                     (byte >= 0xf0 && byte <= 0xf4)) {
                scr->utf8_bytes[0] = byte;
                scr->utf8_length = 1;
                scr->utf8_expected = byte < 0xe0 ? 2 : byte < 0xf0 ? 3 : 4;
            } else cps[count++] = 0xfffd;
        }
        for (unsigned int n = 0; n < count; n++) {
            screen_damage_t damage;
            screen_feed(scr, cps[n], color_back, color_fore, &damage);
            if (visible && !needs_refresh) {
                if (damage.kind == SCREEN_ALL)
                    needs_refresh = true;
                else
                    screen_copy_damage(&system_screen, scr, damage);
            }
        }
    }
    if (visible && needs_refresh) {
        screen_copy(&system_screen, scr);
        system_screen.cursor_drawn = false;
    } else if (visible)
        screen_copy_state(&system_screen, scr);
    if (visible && scr->cursor_visible && scr->cursor_blink_on)
        screen_cursor_overlay(&system_screen, scr);
    spin_unlock(&system_screen.lock);
    spin_unlock(&scr->lock);
}

void color_print(const char* str, uint32_t color_back, uint32_t color_fore)
{
    screen_print(&tty_screens[__atomic_load_n(&current_tty, __ATOMIC_ACQUIRE)],
                 str, color_back, color_fore);
}

void screen_switch(int idx)
{
    if (idx < 0 || idx >= MAX_TTYS) return;
    if (!tty_screens[idx].vbuffer) return; // 未初始化

    screen_t *src = &tty_screens[idx];
    screen_t *dst = &system_screen;

    spin_lock(&src->lock);
    spin_lock(&dst->lock);

    src->cursor_blink_on = true;
    cursor_blink_deadline_ns = 0;
    screen_copy(dst, src);
    dst->cursor_drawn = false;
    if (src->cursor_visible && src->cursor_blink_on)
        screen_cursor_overlay(dst, src);

    /* Readers choose a TTY before taking its lock, so the index is atomic. */
    __atomic_store_n(&current_tty, idx, __ATOMIC_RELEASE);

    spin_unlock(&dst->lock);
    spin_unlock(&src->lock);
}
