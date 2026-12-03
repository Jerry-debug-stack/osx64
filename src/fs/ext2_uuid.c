#include <stdint.h>
#include "fs/ext2.h"
#include "fs/block.h"
#include "mm/mm.h"
#include "lib/string.h"
#include "uerror.h"

static bool ext2_uuid_super_valid(const uint8_t *buf)
{
    return buf[EXT2_MAGIC_OFFSET] == (EXT2_SUPER_MAGIC & 0xff) &&
           buf[EXT2_MAGIC_OFFSET + 1] == (EXT2_SUPER_MAGIC >> 8);
}

static int ext2_uuid_location(const partition_t *part, uint64_t *lba, uint32_t *count,
                              uint32_t *offset, uint32_t *bytes)
{
    if (!part)
        return -1;
    if (part->device.block_size == 512) {
        *lba = 2;
        *count = 2;
        *offset = 0;
        *bytes = 1024;
    } else if (part->device.block_size == 4096) {
        *lba = 0;
        *count = 1;
        *offset = 1024;
        *bytes = 4096;
    } else {
        return -1;
    }
    return 0;
}

static void uuid_to_string(uint8_t *uuid, char *out)
{
    // 十六进制字符表
    const char hex[] = "0123456789abcdef";
    int pos = 0;

    for (int i = 0; i < 16; i++) {
        // 取当前字节的高 4 位和低 4 位
        uint8_t high = uuid[i] >> 4;  // 高半字节
        uint8_t low = uuid[i] & 0x0F; // 低半字节

        // 转换为字符并存入缓冲区
        out[pos++] = hex[high];
        out[pos++] = hex[low];

        // 在特定位置插入连字符（标准 UUID 格式：8-4-4-4-12）
        if (i == 3 || i == 5 || i == 7 || i == 9) {
            out[pos++] = '-';
        }
    }

    out[36] = '\0'; // 字符串结束符
}

int ext2_read_uuid(partition_t *part)
{
    uint64_t lba;
    uint32_t count, offset, bytes;
    if (ext2_uuid_location(part, &lba, &count, &offset, &bytes) != 0)
        return OS_ERR_UNSUPPORTED;
    uint8_t *buf = kmalloc(bytes);
    if (!buf)
        return OS_ERR_NO_MEMORY;
    int ret = partition_read(&part->device, lba, count, buf);
    if (ret != 0) {
        kfree(buf);
        return ret < 0 ? ret : OS_ERR_IO;
    }
    if (!ext2_uuid_super_valid(buf + offset)) {
        kfree(buf);
        return OS_ERR_BAD_FORMAT;
    }
    uint8_t *uuid = buf + offset + EXT2_UUID_OFFSET;
    char *new_uuid = kmalloc(37);
    if (!new_uuid) {
        kfree(buf);
        return OS_ERR_NO_MEMORY;
    }
    uuid_to_string(uuid, new_uuid);
    char *old_uuid = part->uuid;
    part->uuid = new_uuid;
    if (old_uuid)
        kfree(old_uuid);
    kfree(buf);
    return 0;
}

static int uuid_hex_digit(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static int uuid_from_string(const char *str, uint8_t *uuid)
{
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

int ext2_write_uuid(partition_t *part, const char *uuid_str)
{
    uint64_t lba;
    uint32_t count, offset, bytes;
    if (ext2_uuid_location(part, &lba, &count, &offset, &bytes) != 0)
        return OS_ERR_UNSUPPORTED;
    uint8_t new_uuid[16];
    if (uuid_from_string(uuid_str, new_uuid) != 0)
        return OS_ERR_INVALID;
    uint8_t *buf = kmalloc(bytes);
    if (!buf)
        return OS_ERR_NO_MEMORY;

    /* ext2 superblock starts 1024 bytes into the partition. */
    int result = partition_read(&part->device, lba, count, buf);
    if (result != 0) {
        kfree(buf);
        return result < 0 ? result : OS_ERR_IO;
    }

    // 验证是否为 ext2 超级块
    if (!ext2_uuid_super_valid(buf + offset)) {
        kfree(buf);
        return OS_ERR_BAD_FORMAT;
    }

    // 更新缓冲区中的 UUID 字段
    memcpy(buf + offset + EXT2_UUID_OFFSET, new_uuid, 16);

    // 将修改后的超级块写回磁盘
    result = partition_write(&part->device, lba, count, buf);

    kfree(buf);
    return result == 0 ? 0 : (result < 0 ? result : OS_ERR_IO);
}
