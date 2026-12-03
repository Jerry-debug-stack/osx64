#include "const.h"
#include "mm/mm.h"
#include "view/view.h"
#include "machine/uart.h"
#include "lib/klog.h"
#include "lib/string.h"
#include "lib/io.h"
#include <stdarg.h>
#include <stdbool.h>
#include "fs/fs.h"

extern bool tty_ready;
extern bool boot_log_copy;
extern screen_t tty_screens[MAX_TTYS];

static uint32_t vsnprintf(char* buf, uint32_t size, const char* fmt, va_list args);

static enum klog_level legacy_level(const char *message)
{
    if (!strncmp(message, "[ PANIC", 7)) return KLOG_CRITICAL;
    if (!strncmp(message, "[ ERROR", 7) || !strncmp(message, "ERROR", 5))
        return KLOG_ERROR;
    if (!strncmp(message, "[ WARN", 6)) return KLOG_WARN;
    return KLOG_INFO;
}

uint32_t color_printf(const char* fmt, uint32_t color_back, uint32_t color_fore, ...)
{
    char buf[1024];
    va_list args;
    va_start(args, color_fore);
    uint32_t written = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    klog_append(legacy_level(buf), "kernel", buf, written);
    if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE)) {
        uart_write(buf, written);
    }
    if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&boot_log_copy, __ATOMIC_ACQUIRE)) {
        screen_print(&tty_screens[0], buf, color_back, color_fore);
    } else if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE)) {
        color_print(buf, color_back, color_fore);
    }
    return written;
}

uint32_t wb_printf(const char* fmt,...){
    char buf[1024];
    va_list args;
    va_start(args, fmt);
    uint32_t written = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    klog_append(legacy_level(buf), "kernel", buf, written);
    if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE)) {
        uart_write(buf, written);
    }
    if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&boot_log_copy, __ATOMIC_ACQUIRE)) {
        screen_print(&tty_screens[0], buf, VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
    } else if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE)) {
        color_print(buf, VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
    }
    return written;
}

void klogf(enum klog_level level, const char *source, const char *fmt, ...)
{
    char buf[384];
    va_list args;
    va_start(args, fmt);
    uint32_t written = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    klog_append(level, source, buf, written);
    if (!__atomic_load_n(&tty_ready, __ATOMIC_ACQUIRE)) {
        uart_write(buf, written);
        uart_write("\n", 1);
        if (__atomic_load_n(&boot_log_copy, __ATOMIC_ACQUIRE)) {
            screen_print(&tty_screens[0], buf, VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
            screen_print(&tty_screens[0], "\n", VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
        } else {
            color_print(buf, VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
            color_print("\n", VIEW_COLOR_BLACK, VIEW_COLOR_WHITE);
        }
    }
}

void panic(const char *fmt, ...)
{
    char buf[768];
    va_list args;
    va_start(args, fmt);
    uint32_t written = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);
    static const char head[] = "\r\n[ PANIC ] ";
    uart_write_emergency(head, sizeof(head) - 1);
    uart_write_emergency(buf, written);
    uart_write_emergency("\r\n", 2);
    halt();
}

uint32_t sprintf(char* buf,const char* fmt,uint32_t size,...){
    va_list args;
    va_start(args, size);
    uint32_t written = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return written;
}

static const char int64_min[] = "-9223372036854775808";

static uint32_t vsnprintf(char* buf, uint32_t size, const char* fmt, va_list args)
{
    if (size == 0)
        return 0;
    uint32_t i = 0;
    uint32_t pos = 0;
    uint32_t numpos;
    uint64_t unsigned_val;
    int64_t signed_val;
    uint8_t char_upper;
    uint8_t with_header = 0;
    char numbuf[32];
    while (fmt[i] != '\0' && pos < size - 1) {
        if (fmt[i] == '%') {
            i++;
            with_header = 0;
            if (fmt[i] == 'c') {
                char ch = (char)va_arg(args, int32_t);
                buf[pos++] = ch;
                i++;
                continue;
            } else if (fmt[i] == 's') {
                char* str = va_arg(args, char*);
                uint32_t j = 0;
                if (str == (void*)0) {
                    str = "(null)";
                }
                while (str[j] != '\0' && pos < size - 1) {
                    buf[pos++] = str[j++];
                }
                i++;
                continue;
            } else if (fmt[i] == '%') {
                buf[pos++] = '%';
                i++;
                continue;
            } else if (fmt[i] == 'p') {
                unsigned_val = va_arg(args, uint64_t);
                char_upper = 0;
                with_header = 1;
                goto parse_hex;
            } else if (fmt[i] == '#') {
                with_header = 1;
                i++;
                goto parse_next;
            } else {
            parse_next:
                if (fmt[i] == 'd' || fmt[i] == 'i') {
                    signed_val = (int64_t)va_arg(args, int32_t);
                    goto parse_signed10;
                } else if (fmt[i] == 'u') {
                    unsigned_val = va_arg(args, uint32_t);
                    goto parse_unsigned10;
                } else if (fmt[i] == 'x') {
                    unsigned_val = va_arg(args, uint32_t);
                    char_upper = 0;
                    goto parse_hex;
                } else if (fmt[i] == 'X') {
                    unsigned_val = va_arg(args, uint32_t);
                    char_upper = 1;
                    goto parse_hex;
                } else if (fmt[i] == 'o') {
                    unsigned_val = va_arg(args, uint32_t);
                    goto parse_octal;
                } else if (fmt[i] == 'h') {
                    i++;
                    if (fmt[i] == 'u') {
                        unsigned_val = (uint16_t)va_arg(args, uint32_t);
                        goto parse_unsigned10;
                    } else if (fmt[i] == 'd' || fmt[i] == 'i') {
                        signed_val = (int16_t)va_arg(args, int32_t);
                        goto parse_signed10;
                    } else if (fmt[i] == 'x') {
                        unsigned_val = (uint16_t)va_arg(args, uint32_t);
                        char_upper = 0;
                        goto parse_hex;
                    } else if (fmt[i] == 'X') {
                        unsigned_val = (uint16_t)va_arg(args, uint32_t);
                        char_upper = 1;
                        goto parse_hex;
                    } else if (fmt[i] == 'o') {
                        unsigned_val = (uint16_t)va_arg(args, uint32_t);
                        goto parse_octal;
                    } else {
                        continue;
                    }
                } else if (fmt[i] == 'l') {
                    i++;
                    if (fmt[i] == 'd' || fmt[i] == 'i') {
                        signed_val = va_arg(args, int64_t);
                        goto parse_signed10;
                    } else if (fmt[i] == 'u') {
                        unsigned_val = va_arg(args, uint64_t);
                        goto parse_unsigned10;
                    } else if (fmt[i] == 'x') {
                        unsigned_val = va_arg(args, uint64_t);
                        char_upper = 0;
                        goto parse_hex;
                    } else if (fmt[i] == 'X') {
                        unsigned_val = va_arg(args, uint64_t);
                        char_upper = 1;
                        goto parse_hex;
                    } else if (fmt[i] == 'o') {
                        unsigned_val = va_arg(args, uint64_t);
                        goto parse_octal;
                    } else {
                        continue;
                    }
                } else {
                    continue;
                }
            }
        parse_signed10:
            if (signed_val < 0) {
                if (signed_val == INT64_MIN) {
                    int32_t j = 0;
                    while (int64_min[j] != '\0' && pos < size - 1) {
                        buf[pos++] = int64_min[j++];
                    }
                    i++;
                    continue;
                } else {
                    buf[pos++] = '-';
                    unsigned_val = (uint64_t)(-signed_val);
                }
            } else {
                unsigned_val = (uint64_t)signed_val;
            }
        parse_unsigned10:
            numpos = 0;
            do {
                numbuf[numpos++] = (unsigned_val % 10) + '0';
                unsigned_val /= 10;
            } while (unsigned_val > 0);
            for (int32_t k = numpos - 1; k >= 0 && pos < size - 1; k--) {
                buf[pos++] = numbuf[k];
            }
            i++;
            continue;
        parse_hex:
            numpos = 0;
            do {
                if ((unsigned_val & 15) < 10) {
                    numbuf[numpos++] = (unsigned_val & 15) + '0';
                } else if (char_upper) {
                    numbuf[numpos++] = (unsigned_val & 15) - 10 + 'A';
                } else {
                    numbuf[numpos++] = (unsigned_val & 15) - 10 + 'a';
                }
                unsigned_val >>= 4;
            } while (unsigned_val > 0);
            if (with_header) {
                numbuf[numpos++] = 'x';
                numbuf[numpos++] = '0';
            }
            // numbuf大小为32字节,完全足够
            for (int32_t k = numpos - 1; k >= 0 && pos < size - 1; k--) {
                buf[pos++] = numbuf[k];
            }
            i++;
            continue;
        parse_octal:
            numpos = 0;
            do {
                numbuf[numpos++] = (unsigned_val & 7) + '0';
                unsigned_val >>= 3;
            } while (unsigned_val > 0);
            // numbuf大小为32字节,完全足够
            if (with_header) {
                numbuf[numpos++] = '0';
            }
            for (int32_t k = numpos - 1; k >= 0 && pos < size - 1; k--) {
                buf[pos++] = numbuf[k];
            }
            i++;
            continue;
        } else {
            buf[pos++] = fmt[i];
        }
        i++;
    }
    buf[pos] = '\0';
    return pos;
}
