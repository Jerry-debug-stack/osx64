#include <stddef.h>
#include <stdbool.h>
#include "multiboot.h"
#include "const.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "view/view.h"
#include "user_boot.h"

#define ROOT_UUID_LENGTH 36
#define CMDLINE_MAX_LENGTH 4096

extern char rootuuid[ROOT_UUID_LENGTH + 1];
extern MM_MANAGER mm;
bool boot_user_module;
static bool is_separator(char ch);

static bool parse_user_source(const char *cmdline, size_t length)
{
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start])) start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end])) end++;
        if (end - start >= 5 &&
            cmdline[start] == 'u' && cmdline[start + 1] == 's' &&
            cmdline[start + 2] == 'e' && cmdline[start + 3] == 'r' &&
            cmdline[start + 4] == '=') {
            if (end - start != 11 ||
                cmdline[start + 5] != 'm' || cmdline[start + 6] != 'o' ||
                cmdline[start + 7] != 'd' || cmdline[start + 8] != 'u' ||
                cmdline[start + 9] != 'l' || cmdline[start + 10] != 'e')
                return false;
            boot_user_module = true;
        }
        start = end;
    }
    return true;
}

static bool is_separator(char ch) {
    return ch == ' ' || ch == '\t';
}

static bool is_hex_digit(char ch) {
    return (ch >= '0' && ch <= '9') ||
           (ch >= 'a' && ch <= 'f') ||
           (ch >= 'A' && ch <= 'F');
}

// Read only whole command-line tokens. A UUID is 8-4-4-4-12 hexadecimal digits.
static bool extract_root_uuid(const char *cmdline, size_t length, char *uuid_buf,
                              size_t capacity) {
    static const char prefix[] = "root=UUID=";
    const size_t prefix_length = sizeof(prefix) - 1;
    if (!cmdline || !uuid_buf || capacity < ROOT_UUID_LENGTH + 1)
        return false;

    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;

        if (end - start >= prefix_length) {
            bool is_root = true;
            for (size_t i = 0; i < prefix_length; i++)
                if (cmdline[start + i] != prefix[i])
                    is_root = false;
            if (is_root) {
                if (end - start != prefix_length + ROOT_UUID_LENGTH)
                    return false;
                const char *uuid = cmdline + start + prefix_length;
                for (size_t i = 0; i < ROOT_UUID_LENGTH; i++) {
                    if (i == 8 || i == 13 || i == 18 || i == 23) {
                        if (uuid[i] != '-')
                            return false;
                    } else if (!is_hex_digit(uuid[i])) {
                        return false;
                    }
                }
                for (size_t i = 0; i < ROOT_UUID_LENGTH; i++)
                    uuid_buf[i] = uuid[i] >= 'A' && uuid[i] <= 'F'
                        ? uuid[i] - 'A' + 'a' : uuid[i];
                uuid_buf[ROOT_UUID_LENGTH] = '\0';
                return true;
            }
        }
        start = end;
    }
    return false;
}

void parse_cmd_line(MULTIBOOT_INFO *info) {
    if (!(info->flags & MULTIBOOT_INFO_CMDLINE) || !info->cmdline) {
        wb_printf("[ PANIC ] missing kernel command line\n");
        halt();
    }

    uint64_t mapped_end = (mm.hpa + 0x1fffffUL) & ~0x1fffffUL;
    if (info->cmdline >= mapped_end) {
        wb_printf("[ PANIC ] command line outside direct map\n");
        halt();
    }
    size_t limit = mapped_end - info->cmdline;
    if (limit > CMDLINE_MAX_LENGTH)
        limit = CMDLINE_MAX_LENGTH;
    const char *cmdline = easy_phy2linear(info->cmdline);
    size_t length = 0;
    while (length < limit && cmdline[length])
        length++;
    if (length == limit || !parse_user_source(cmdline, length) ||
        !extract_root_uuid(cmdline, length, rootuuid, sizeof(rootuuid))) {
        wb_printf("[ PANIC ] invalid root=UUID or user= option\n");
        halt();
    }
    wb_printf("[CMDLINE] grub says that root is UUID=%s\n", rootuuid);
}
