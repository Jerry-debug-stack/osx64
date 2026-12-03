#include <stdint.h>
#include "sysapi.h"
#include "uconst.h"
#include "ustring.h"
#include "mem.h"
#include "uprintf.h"

#define BLOCK_BATCH_BYTES (32 * 1024)

/* Offsets and lengths at the dd interface are bytes. Block-device syscalls
 * instead count logical blocks, whose size comes from fstat().
 * 返回 0 成功，-1 失败。
 */
static int read_bytes(int fd, size_t block_size, off_t offset, void *buf, size_t len, char *scratch)
{
    char *ptr = (char *)buf;
    size_t remaining = len;
    off_t cur_off = offset;

    if (block_size) {
        /* Full aligned sectors can use one block-device request. Keep the
         * partial edge on the existing one-sector scratch path. */
        while (remaining > 0) {
            off_t sector = cur_off / block_size;
            size_t sector_off = cur_off % block_size;
            if (!sector_off && remaining >= block_size) {
                size_t blocks = remaining / block_size;
                size_t limit = BLOCK_BATCH_BYTES / block_size;
                if (blocks > limit)
                    blocks = limit;
                if (lseek(fd, sector, SEEK_SET) < 0 || read(fd, ptr, blocks) != (ssize_t)blocks) {
                    dprintf(2, "dd: block-device read error\n");
                    return -1;
                }
                size_t bytes = blocks * block_size;
                ptr += bytes;
                cur_off += bytes;
                remaining -= bytes;
                continue;
            }
            size_t to_read = block_size - sector_off;
            if (to_read > remaining)
                to_read = remaining;

            /* 定位到该扇区（lseek 参数为扇区号） */
            if (lseek(fd, sector, SEEK_SET) < 0) {
                dprintf(2, "dd: block-device seek error\n");
                return -1;
            }

            /* 读取一个扇区（read 返回扇区数，期望为 1） */
            ssize_t n = read(fd, scratch, 1);
            if (n != 1) {
                dprintf(2, "dd: block-device read error\n");
                return -1;
            }

            memcpy(ptr, scratch + sector_off, to_read);
            ptr += to_read;
            cur_off += to_read;
            remaining -= to_read;
        }
    } else {
        /* 普通文件：以字节为单位，可能需多次 read 才能读完 */
        if (lseek(fd, offset, SEEK_SET) < 0) {
            dprintf(2, "dd: seek error\n");
            return -1;
        }
        while (remaining > 0) {
            ssize_t n = read(fd, ptr, remaining);
            if (n <= 0) {
                if (n == 0)
                    dprintf(2, "dd: unexpected EOF\n");
                else
                    dprintf(2, "dd: read error\n");
                return -1;
            }
            ptr += n;
            remaining -= n;
        }
    }
    return 0;
}

/* 将 buf 中 len 字节写入文件描述符 fd 的 offset 处。
 * 块设备的 read/write 长度和 lseek 位置以设备逻辑块为单位。
 * 返回 0 成功，-1 失败。
 */
static int write_bytes(int fd, size_t block_size, off_t offset, void *buf, size_t len,
                       char *scratch)
{
    char *ptr = (char *)buf;
    size_t remaining = len;
    off_t cur_off = offset;

    if (block_size) {
        /* Batch full sectors; only partial edge sectors need read-modify-
         * write. The raw block interface counts sectors, not bytes. */
        while (remaining > 0) {
            off_t sector = cur_off / block_size;
            size_t sector_off = cur_off % block_size;
            if (!sector_off && remaining >= block_size) {
                size_t blocks = remaining / block_size;
                size_t limit = BLOCK_BATCH_BYTES / block_size;
                if (blocks > limit)
                    blocks = limit;
                if (lseek(fd, sector, SEEK_SET) < 0 || write(fd, ptr, blocks) != (ssize_t)blocks) {
                    dprintf(2, "dd: block-device write error\n");
                    return -1;
                }
                size_t bytes = blocks * block_size;
                ptr += bytes;
                cur_off += bytes;
                remaining -= bytes;
                continue;
            }
            size_t to_write = block_size - sector_off;
            if (to_write > remaining)
                to_write = remaining;

            /* 如果不是完整扇区，需要先读出现有内容 */
            if (sector_off != 0 || to_write != block_size) {
                if (lseek(fd, sector, SEEK_SET) < 0) {
                    dprintf(2, "dd: block-device read seek error\n");
                    return -1;
                }
                ssize_t n = read(fd, scratch, 1);
                if (n != 1) {
                    dprintf(2, "dd: block-device read error\n");
                    return -1;
                }
            }

            /* 将新数据拷贝到临时缓冲区的正确位置 */
            memcpy(scratch + sector_off, ptr, to_write);

            /* 写回整个扇区 */
            if (lseek(fd, sector, SEEK_SET) < 0) {
                dprintf(2, "dd: block-device write seek error\n");
                return -1;
            }
            ssize_t n = write(fd, scratch, 1);
            if (n != 1) {
                dprintf(2, "dd: block-device write error\n");
                return -1;
            }

            ptr += to_write;
            cur_off += to_write;
            remaining -= to_write;
        }
    } else {
        /* 普通文件：以字节为单位，循环写入 */
        if (lseek(fd, offset, SEEK_SET) < 0) {
            dprintf(2, "dd: seek error\n");
            return -1;
        }
        while (remaining > 0) {
            ssize_t n = write(fd, ptr, remaining);
            if (n <= 0) {
                dprintf(2, "dd: write error\n");
                return -1;
            }
            ptr += n;
            remaining -= n;
        }
    }
    return 0;
}

#define CHUNK_SIZE (1024 * 1024) /* 1MB 缓冲区 */

int main(char *argv[])
{
    if (argv == NULL || argv[0] == NULL || argv[1] == NULL || argv[2] == NULL || argv[3] == NULL ||
        argv[4] == NULL || argv[5] != NULL) {
        dprintf(2, "usage: dd input output write_offset read_offset length\n");
        exit(2);
    }

    char *input_file = argv[0];
    char *output_file = argv[1];
    char *write_off_str = argv[2];
    char *read_off_str = argv[3];
    char *len_str = argv[4];

    off_t write_offset;
    off_t read_offset;
    off_t length;

    if (sscanf(write_off_str, "%ld", &write_offset) != 1) {
        dprintf(2, "dd: invalid write_offset\n");
        exit(2);
    }
    if (sscanf(read_off_str, "%ld", &read_offset) != 1) {
        dprintf(2, "dd: invalid read_offset\n");
        exit(2);
    }
    if (sscanf(len_str, "%ld", &length) != 1) {
        dprintf(2, "dd: invalid len\n");
        exit(2);
    }

    /* 打开输入文件 */
    int infd = open(input_file, O_RDONLY, 0);
    if (infd < 0) {
        dprintf(2, "dd: cannot open input\n");
        exit(1);
    }
    /* 打开输出文件（需要读写权限，因为可能读-修改-写） */
    int outfd = open(output_file, O_RDWR, 0);
    if (outfd < 0) {
        dprintf(2, "dd: cannot open output\n");
        close(infd);
        exit(1);
    }

    struct stat st_in, st_out;
    if (fstat(infd, &st_in) < 0) {
        dprintf(2, "dd: cannot stat input\n");
        close(infd);
        close(outfd);
        exit(1);
    }
    if (fstat(outfd, &st_out) < 0) {
        dprintf(2, "dd: cannot stat output\n");
        close(infd);
        close(outfd);
        exit(1);
    }

    int in_is_blk = (st_in.mode & S_IFMT) == S_IFBLK;
    int out_is_blk = (st_out.mode & S_IFMT) == S_IFBLK;
    size_t in_block_size = in_is_blk ? st_in.block_size : 0;
    size_t out_block_size = out_is_blk ? st_out.block_size : 0;
    if ((in_is_blk && in_block_size != 512 && in_block_size != 4096) ||
        (out_is_blk && out_block_size != 512 && out_block_size != 4096)) {
        dprintf(2, "dd: unsupported device block size\n");
        close(infd);
        close(outfd);
        exit(1);
    }

    if (length < 0) {
        length = (off_t)st_in.file_size * st_in.block_size;
        if (length < 0) { /* 防止溢出导致的负数 */
            dprintf(2, "dd: output file size too large\n");
            close(infd);
            close(outfd);
            exit(1);
        }
    }
    printf("length:%ld\n", length);

    if (length == 0) {
        /* 没有数据要复制，直接成功退出 */
        close(infd);
        close(outfd);
        exit(0);
    }

    /* 分配固定大小的缓冲区（只分配一次，循环复用） */
    size_t scratch_size = in_block_size > out_block_size ? in_block_size : out_block_size;
    char *buffer = (char *)malloc(CHUNK_SIZE + scratch_size);
    if (buffer == NULL) {
        dprintf(2, "dd: out of memory\n");
        close(infd);
        close(outfd);
        exit(1);
    }

    char *scratch = buffer + CHUNK_SIZE;
    off_t remaining = length;
    off_t read_pos = read_offset;
    off_t write_pos = write_offset;

    while (remaining > 0) {
        size_t chunk = (remaining > CHUNK_SIZE) ? CHUNK_SIZE : (size_t)remaining;

        /* 从输入文件读取一个块 */
        if (read_bytes(infd, in_block_size, read_pos, buffer, chunk, scratch) < 0) {
            dprintf(2, "dd: read failed at byte offset %ld\n", (long long)read_pos);
            free(buffer);
            close(infd);
            close(outfd);
            exit(1);
        }

        /* 写入输出文件 */
        if (write_bytes(outfd, out_block_size, write_pos, buffer, chunk, scratch) < 0) {
            dprintf(2, "dd: write failed at byte offset %ld\n", (long long)write_pos);
            free(buffer);
            close(infd);
            close(outfd);
            exit(1);
        }

        read_pos += chunk;
        write_pos += chunk;
        remaining -= chunk;
    }

    free(buffer);
    close(infd);
    close(outfd);
    exit(0);
}
