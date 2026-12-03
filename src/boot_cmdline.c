#include <stddef.h>
#include <stdbool.h>
#include "multiboot.h"
#include "const.h"
#include "mm/mm.h"
#include "mm/page_pool.h"
#include "view/view.h"
#include "user_boot.h"
#include "net/net.h"
#include "machine/debug.h"
#include "fs/block_cache.h"
#include "lib/string.h"

#define ROOT_UUID_LENGTH 36
#define CMDLINE_MAX_LENGTH 4096

extern char rootuuid[ROOT_UUID_LENGTH + 1];
extern MM_MANAGER mm;
bool boot_user_module;
char boot_release[16] = "fallback";
static bool is_separator(char ch);

static bool token_starts_with(const char *text, const char *prefix, size_t length)
{
    for (size_t i = 0; i < length; i++)
        if (text[i] != prefix[i])
            return false;
    return true;
}

static bool parse_block_cache(const char *cmdline, size_t length)
{
    static const char prefix[] = "block.cache=";
    bool found = false;
    enum block_cache_mode selected = BLOCK_CACHE_DEFAULT;
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;
        if (end - start >= sizeof(prefix) - 1 &&
            token_starts_with(cmdline + start, prefix, sizeof(prefix) - 1)) {
            if (found)
                return false;
            found = true;
            const char *value = cmdline + start + sizeof(prefix) - 1;
            size_t value_len = end - start - (sizeof(prefix) - 1);
            if (value_len == 3 && token_starts_with(value, "off", 3))
                selected = BLOCK_CACHE_OFF;
            else if (value_len == 4 && token_starts_with(value, "read", 4))
                selected = BLOCK_CACHE_READ;
            else if (value_len == 9 && token_starts_with(value, "writeback", 9))
                selected = BLOCK_CACHE_WRITEBACK;
            else
                return false;
        }
        start = end;
    }
    block_cache_set_mode(selected);
    return true;
}

static bool extract_ipv4_option(const char *cmdline, size_t length, const char *prefix,
                                size_t prefix_length, uint32_t *value, bool *found)
{
    *value = 0;
    *found = false;
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;
        if (end - start >= prefix_length &&
            token_starts_with(cmdline + start, prefix, prefix_length)) {
            if (*found)
                return false;
            *found = true;
            uint32_t octets[4] = {0};
            size_t part = 0;
            size_t digits = 0;
            for (size_t at = start + prefix_length; at < end; at++) {
                char ch = cmdline[at];
                if (ch == '.') {
                    if (!digits || part == 3)
                        return false;
                    part++;
                    digits = 0;
                } else if (ch >= '0' && ch <= '9') {
                    if (++digits > 3)
                        return false;
                    octets[part] = octets[part] * 10 + ch - '0';
                    if (octets[part] > 255)
                        return false;
                } else {
                    return false;
                }
            }
            if (part != 3 || !digits)
                return false;
            *value = (octets[0] << 24) | (octets[1] << 16) | (octets[2] << 8) | octets[3];
        }
        start = end;
    }
    return true;
}

static bool extract_debug_core(const char *cmdline, size_t length)
{
    static const char prefix[] = "debug.core=";
    const size_t prefix_length = sizeof(prefix) - 1;
    bool found = false;
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;
        if (end - start >= prefix_length &&
            token_starts_with(cmdline + start, prefix, prefix_length)) {
            if (found)
                return false;
            found = true;
            if (end == start + prefix_length)
                return false;
            uint64_t value = 0;
            for (size_t at = start + prefix_length; at < end; at++) {
                char ch = cmdline[at];
                if (ch < '0' || ch > '9')
                    return false;
                value = value * 10 + (uint64_t)(ch - '0');
                if (value > UINT32_MAX)
                    return false;
            }
            debug_cpu_id = (uint32_t)value;
            debug_core_enabled = value != 0;
        }
        start = end;
    }
    return true;
}

static bool parse_user_source(const char *cmdline, size_t length)
{
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;
        if (end - start >= 5 && cmdline[start] == 'u' && cmdline[start + 1] == 's' &&
            cmdline[start + 2] == 'e' && cmdline[start + 3] == 'r' && cmdline[start + 4] == '=') {
            if (end - start != 11 || cmdline[start + 5] != 'm' || cmdline[start + 6] != 'o' ||
                cmdline[start + 7] != 'd' || cmdline[start + 8] != 'u' ||
                cmdline[start + 9] != 'l' || cmdline[start + 10] != 'e')
                return false;
            boot_user_module = true;
        }
        start = end;
    }
    return true;
}

static bool parse_release(const char *cmdline, size_t length)
{
    static const char prefix[] = "os.release=";
    bool found = false;
    for (size_t start = 0; start < length;) {
        while (start < length && is_separator(cmdline[start]))
            start++;
        size_t end = start;
        while (end < length && !is_separator(cmdline[end]))
            end++;
        if (end - start >= sizeof(prefix) - 1 &&
            token_starts_with(cmdline + start, prefix, sizeof(prefix) - 1)) {
            if (found)
                return false;
            found = true;
            size_t n = end - start - (sizeof(prefix) - 1);
            const char *id = cmdline + start + sizeof(prefix) - 1;
            if (n == 8 && !memcmp(id, "fallback", 8)) {
                memcpy(boot_release, "fallback", 9);
            } else {
                if (n != 9 || id[0] != 'v')
                    return false;
                for (size_t i = 1; i < n; i++)
                    if (!((id[i] >= '0' && id[i] <= '9') || (id[i] >= 'a' && id[i] <= 'f')))
                        return false;
                memcpy(boot_release, id, n);
                boot_release[n] = 0;
            }
        }
        start = end;
    }
    return true;
}

static bool is_separator(char ch)
{
    return ch == ' ' || ch == '\t';
}

static bool is_hex_digit(char ch)
{
    return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
}

// Read only whole command-line tokens. A UUID is 8-4-4-4-12 hexadecimal digits.
static bool extract_root_uuid(const char *cmdline, size_t length, char *uuid_buf, size_t capacity)
{
    static const char prefix[] = "root=UUID=";
    const size_t prefix_length = sizeof(prefix) - 1;
    if (!cmdline || !uuid_buf || capacity < ROOT_UUID_LENGTH + 1)
        return false;
    bool found = false;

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
                if (found || end - start != prefix_length + ROOT_UUID_LENGTH)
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
                    uuid_buf[i] = uuid[i] >= 'A' && uuid[i] <= 'F' ? uuid[i] - 'A' + 'a' : uuid[i];
                uuid_buf[ROOT_UUID_LENGTH] = '\0';
                found = true;
            }
        }
        start = end;
    }
    return found;
}

void parse_cmd_line(MULTIBOOT_INFO *info)
{
    if (!(info->flags & MULTIBOOT_INFO_CMDLINE) || !info->cmdline) {
        wb_printf("[ PANIC ] missing kernel command line\n");
        halt();
    }

    uint64_t mapped_end = (mm.highest_physical_address + 0x1fffffUL) & ~0x1fffffUL;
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
    uint32_t net_ip, net_mask, net_gateway;
    bool has_ip, has_mask, has_gateway;
    if (length == limit || !parse_user_source(cmdline, length) ||
        !parse_block_cache(cmdline, length) || !parse_release(cmdline, length) ||
        !extract_debug_core(cmdline, length) ||
        !extract_ipv4_option(cmdline, length, "net.ip=", 7, &net_ip, &has_ip) ||
        !extract_ipv4_option(cmdline, length, "net.mask=", 9, &net_mask, &has_mask) ||
        !extract_ipv4_option(cmdline, length, "net.gateway=", 12, &net_gateway, &has_gateway) ||
        !extract_root_uuid(cmdline, length, rootuuid, sizeof(rootuuid)) ||
        (!has_ip && (has_mask || has_gateway))) {
        wb_printf("[ PANIC ] invalid root=UUID, user=, debug.core, or net.* option\n");
        halt();
    }
    if (net_ip && !has_mask)
        net_mask = 0xffffff00U;
    if (net_configure(net_ip, net_mask, net_gateway)) {
        wb_printf("[ PANIC ] invalid IPv4 address, mask, or gateway\n");
        halt();
    }
    wb_printf("[CMDLINE] grub says that root is UUID=%s\n", rootuuid);
}
