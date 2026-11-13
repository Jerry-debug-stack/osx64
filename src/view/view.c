#include "view/view.h"
#include "const.h"
#include "lib/string.h"
#include "mm/mm.h"
#include "multiboot.h"
#include "view/font.h"
#include "machine/uart.h"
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

screen_t tty_screens[MAX_TTYS];

// 系统显存对应的屏幕（直接映射到显存）
screen_t system_screen;
int current_tty;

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
    system_screen.disp_position = 0;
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
        scr->disp_position = 0;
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

static bool print_char(screen_t *scr, uint8_t ch, uint32_t color_back, uint32_t color_fore)
{
    if (ch == BACK_SPACE) {
        back_space(scr);
        print_rect(scr, scr->disp_position, CHAR_X, CHAR_Y, color_back);
        return false;
    } else if (ch == NEXT_LINE) {
        return next_line(scr);
    } else if (ch == NEXT_PAGE) {
        screen_clear(scr, color_back);
        set_position(scr, 0, 0);
        return false;
    } else {
        if (ch >= sizeof(font_ascii) / sizeof(font_ascii[0]))
            ch = '?';
        for (uint8_t i = 0; i < CHAR_Y; i++) {
            for (uint8_t j = 0; j < CHAR_X; j++) {
                if ((font_ascii[ch][i] >> (7 - j)) & 0x1)
                    scr->vbuffer[scr->disp_position + i * scr->stride_pixels + j] = color_fore;
                else
                    scr->vbuffer[scr->disp_position + i * scr->stride_pixels + j] = color_back;
            }
        }
        return move_to_next_pos(scr);
    }
}

static void screen_copy(screen_t *dst, const screen_t *src)
{
    for (uint32_t y = 0; y < SCREEN_HEIGHT; y++) {
        uint32_t *dst_row = dst->vbuffer + y * dst->stride_pixels;
        const uint32_t *src_row = src->vbuffer + y * src->stride_pixels;
        for (uint32_t x = 0; x < SCREEN_WIDTH; x++)
            dst_row[x] = src_row[x];
    }
    set_position(dst, src->disp_c_x, src->disp_c_y);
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
    uint32_t i = 0;
    while (str[i] != 0) {
        bool scrolled = print_char(scr, (uint8_t)str[i], color_back, color_fore);
        if (visible && !needs_refresh && !scrolled)
            print_char(&system_screen, (uint8_t)str[i], color_back, color_fore);
        needs_refresh |= scrolled;
        i++;
    }
    if (visible && needs_refresh)
        screen_copy(&system_screen, scr);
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

    screen_copy(dst, src);

    /* Readers choose a TTY before taking its lock, so the index is atomic. */
    __atomic_store_n(&current_tty, idx, __ATOMIC_RELEASE);

    spin_unlock(&dst->lock);
    spin_unlock(&src->lock);
}
