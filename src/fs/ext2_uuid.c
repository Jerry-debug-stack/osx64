#include <stdint.h>
#include "fs/ext2.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "lib/string.h"

static bool ext2_uuid_super_valid(const uint8_t *buf) {
    return buf[EXT2_MAGIC_OFFSET] == (EXT2_SUPER_MAGIC & 0xff) &&
           buf[EXT2_MAGIC_OFFSET + 1] == (EXT2_SUPER_MAGIC >> 8);
}

static void uuid_to_string(uint8_t *uuid, char *out) {
    // 十六进制字符表
    const char hex[] = "0123456789abcdef";
    int pos = 0;

    for (int i = 0; i < 16; i++) {
        // 取当前字节的高 4 位和低 4 位
        uint8_t high = uuid[i] >> 4;   // 高半字节
        uint8_t low  = uuid[i] & 0x0F; // 低半字节

        // 转换为字符并存入缓冲区
        out[pos++] = hex[high];
        out[pos++] = hex[low];

        // 在特定位置插入连字符（标准 UUID 格式：8-4-4-4-12）
        if (i == 3 || i == 5 || i == 7 || i == 9) {
            out[pos++] = '-';
        }
    }

    out[36] = '\0';  // 字符串结束符
}

void ext2_read_uuid(partition_t *part){
    uint8_t *buf = kmalloc(1024);
    if (!buf)
        return;
    if (partition_read(&part->device,2,2,buf))
        goto end;
    if (!ext2_uuid_super_valid(buf))
        goto end;
    uint8_t *uuid = buf + EXT2_UUID_OFFSET;
    char *new_uuid = kmalloc(37);
    if (!new_uuid)
        goto end;
    uuid_to_string(uuid,new_uuid);
    char *old_uuid = part->uuid;
    part->uuid = new_uuid;
    if (old_uuid)
        kfree(old_uuid);
end:
    kfree(buf);
    return;
}

static int uuid_hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int uuid_from_string(const char *str, uint8_t *uuid) {
    if (!str)
        return -1;
    for (int pos = 0; pos < 36; pos++) {
        if (str[pos] == '\0')
            return -1;
    }
    if (str[36] != '\0')
        return -1;
    int i = 0;
    for (int j = 0; j < 16; j++) {
        if (i == 8 || i == 13 || i == 18 || i == 23) {
            if (str[i++] != '-')
                return -1;
        }
        int high = uuid_hex_digit(str[i++]);
        int low = uuid_hex_digit(str[i++]);
        if (high < 0 || low < 0)
            return -1;
        uuid[j] = (high << 4) | low;
    }
    return i == 36 ? 0 : -1;
}

int ext2_write_uuid(partition_t *part, const char *uuid_str) {
    uint8_t *buf = kmalloc(1024);
    if (!buf) return -1;

    // 读取超级块（块大小为512字节，超级块位于块2，占用2块）
    if (partition_read(&part->device, 2, 2, buf) != 0) {
        kfree(buf);
        return -1;
    }

    // 验证是否为 ext2 超级块
    if (!ext2_uuid_super_valid(buf)) {
        kfree(buf);
        return -1;
    }

    // 将字符串转换为二进制 UUID
    uint8_t new_uuid[16];
    if (uuid_from_string(uuid_str, new_uuid) != 0) {
        kfree(buf);  // 格式错误，不写入
        return -1;
    }

    // 更新缓冲区中的 UUID 字段
    memcpy(buf + EXT2_UUID_OFFSET, new_uuid, 16);

    // 将修改后的超级块写回磁盘
    int result = partition_write(&part->device, 2, 2, buf);

    kfree(buf);
    return result == 0 ? 0 : -1;
}


