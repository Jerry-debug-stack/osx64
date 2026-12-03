#ifndef OS_VIEW_H
#define OS_VIEW_H

#include <stdint.h>
#include <stdarg.h>
#include "lib/safelist.h"

#define VIEW_COLOR_WHITE 0xffffffff
#define VIEW_COLOR_RED 0x00ff0000
#define VIEW_COLOR_GREEN 0x0000ff00
#define VIEW_COLOR_BLUE 0x000000ff
#define VIEW_COLOR_BLACK 0x0
#define MAX_TTYS 8
#define VIEW_COLUMNS 100
#define VIEW_ROWS 37
// 屏幕结构体，每个终端一个
typedef struct {
    /* Backing pixels and cursor state for one virtual terminal. */
    uint32_t *vbuffer;      // 像素缓冲区（内存）
    uint32_t stride_pixels; // 一行在缓冲区中占用的像素数
    uint16_t disp_c_x;      // 当前字符列
    uint16_t disp_c_y;      // 当前字符行
    uint16_t saved_c_x;     // ESC 7 / CSI s saved cursor
    uint16_t saved_c_y;
    bool saved_cursor_valid;
    uint32_t disp_position; // 像素偏移（对应显存中的位置）
    /* Escape sequence parser and display mode. */
    uint16_t csi_param[2];
    uint8_t csi_state; // 0: text, 1: ESC, 2: CSI, 3: discard CSI
    uint8_t csi_index;
    uint8_t csi_length;
    bool csi_has_digit[2];
    bool csi_private;
    bool cursor_visible;
    bool cursor_blink_on; // current blink phase for this screen
    bool cursor_block;    // block insert cursor vs underline overwrite
    bool cursor_drawn;    // hardware framebuffer overlay only
    /* Cell widths and UTF-8 state span separate write calls. */
    /* 0=empty, 1=one cell, 2=wide start, 3=wide continuation. */
    uint8_t cell_width[VIEW_ROWS][VIEW_COLUMNS];
    uint8_t utf8_bytes[4];
    uint8_t utf8_length;
    uint8_t utf8_expected;
    spinlock_t lock;
} screen_t;

void color_print(const char *str, uint32_t color_back, uint32_t color_fore);
uint32_t color_printf(const char *fmt, uint32_t color_back, uint32_t color_fore, ...);
uint32_t wb_printf(const char *fmt, ...);
uint32_t sprintf(char *buf, const char *fmt, uint32_t size, ...);
void panic(const char *fmt, ...) __attribute__((noreturn));
void screen_print(screen_t *scr, const char *str, uint32_t color_back, uint32_t color_fore);
void screen_switch(int idx);
void screen_cursor_tick(void);
void sync_screen(void);
void screen_get_text_size(uint16_t *columns, uint16_t *rows);
void screen_load_font(void);

#endif
