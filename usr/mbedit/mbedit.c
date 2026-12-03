#include "uprintf.h"
#include "ustring.h"
#include "uconst.h"
#include "sysapi.h"
#include "mem.h"
#include "uinput.h"

#define NULL ((void *)0)

// 常量定义
#define SECTOR_SIZE 512
#define MBR_PART_OFFSET 446
#define PART_ENTRY_SIZE 16
#define MBR_SIGN_OFFSET 510
#define MBR_SIGNATURE 0xAA55

// 分区表项结构（紧凑对齐）
typedef struct {
    unsigned char boot_flag;    // 0x80 表示活动
    unsigned char start_chs[3]; // 起始CHS地址（通常忽略）
    unsigned char type;         // 分区类型
    unsigned char end_chs[3];   // 结束CHS地址
    unsigned int start_lba;     // 起始LBA（小端）
    unsigned int sectors;       // 扇区数（小端）
} __attribute__((packed)) partition_t;

_Static_assert(sizeof(partition_t) == 16, "MBR partition entry layout");

static uint64_t rw_size;

static uint32_t load_le32(const unsigned char *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_le32(unsigned char *p, uint32_t value)
{
    p[0] = (unsigned char)value;
    p[1] = (unsigned char)(value >> 8);
    p[2] = (unsigned char)(value >> 16);
    p[3] = (unsigned char)(value >> 24);
}

static int read_mbr(int fd, unsigned char *mbr, partition_t *parts)
{
    if (lseek(fd, 0, 0) != 0)
        return -1;
    if (read(fd, (void *)mbr, rw_size) != (ssize_t)rw_size)
        return -1;

    for (int i = 0; i < 4; i++) {
        unsigned char *p = mbr + MBR_PART_OFFSET + i * PART_ENTRY_SIZE;
        parts[i].boot_flag = p[0];
        parts[i].type = p[4];
        parts[i].start_lba = load_le32(p + 8);
        parts[i].sectors = load_le32(p + 12);
    }
    return 0;
}

static int write_mbr(int fd, unsigned char *mbr, partition_t *parts)
{
    for (int i = 0; i < 4; i++) {
        unsigned char *p = mbr + MBR_PART_OFFSET + i * PART_ENTRY_SIZE;
        p[0] = parts[i].boot_flag;
        p[4] = parts[i].type;
        store_le32(p + 8, parts[i].start_lba);
        store_le32(p + 12, parts[i].sectors);
    }
    mbr[MBR_SIGN_OFFSET] = MBR_SIGNATURE & 0xff;
    mbr[MBR_SIGN_OFFSET + 1] = MBR_SIGNATURE >> 8;
    if (lseek(fd, 0, 0) != 0)
        return -1;
    if (write(fd, (void *)mbr, rw_size) != (ssize_t)rw_size)
        return -1;
    return 0;
}

// 打印分区表
static void print_parts(partition_t *parts)
{
    printf("Num  Boot  Type    Start LBA    Sectors\n");
    for (int i = 0; i < 4; i++) {
        printf("%d    %s    0x%x    %u    %u\n", i + 1, (parts[i].boot_flag & 0x80) ? "*" : " ",
               parts[i].type, parts[i].start_lba, parts[i].sectors);
    }
}

static char *read_line(void)
{
    static input_line_reader_t reader = {.fd = 0};
    char buf[256];
    for (;;) {
        int result = input_line_next(&reader, buf, sizeof(buf));
        if (result == INPUT_LINE_INVALID || result == INPUT_LINE_TTY_OVERFLOW) {
            printf("input line too long or contains NUL\nmbr> ");
            continue;
        }
        if (result != INPUT_LINE_READY)
            return NULL;
        char *line = (char *)malloc(strlen(buf) + 1);
        if (!line)
            return NULL;
        strcpy(line, buf);
        return line;
    }
}

// ---------- 主程序 ----------
int main(char *argv[])
{
    const char *dev;
    if (argv && argv[0]) {
        dev = argv[0];
    } else {
        dprintf(2, "usage: mbedit <device>   (e.g. /dev/sda)\n");
        exit(2);
    }

    int fd = open(dev, O_RDWR, 0);
    if (fd < 0) {
        dprintf(2, "mbedit: cannot open %s\n", dev);
        exit(1);
    }

    stat_t stat;
    if (fstat(fd, &stat)) {
        dprintf(2, "mbedit: cannot stat device\n");
        exit(1);
    }

    size_t mbr_bytes;
    if ((stat.mode & S_IFMT) == S_IFREG) {
        printf("A normal file opened\n");
        rw_size = 512;
        mbr_bytes = 512;
    } else if ((stat.mode & S_IFMT) == S_IFBLK &&
               (stat.block_size == 512 || stat.block_size == 4096)) {
        printf("A disk opened\n");
        rw_size = stat.block_size;
        mbr_bytes = stat.block_size;
    } else {
        dprintf(2, "mbedit: unsupported device block size or type\n");
        close(fd);
        exit(1);
    }

    /* Block-device read/write counts are bytes. Transfer one full logical
     * block and preserve bytes beyond the MBR on a 4 KiB device. */
    uint8_t *mbr = (uint8_t *)malloc(mbr_bytes);
    if (!mbr) {
        dprintf(2, "mbedit: out of memory\n");
        exit(1);
    }

    partition_t parts[4];
    int ret = read_mbr(fd, mbr, parts);
    if (ret < 0) {
        dprintf(2, "mbedit: cannot read MBR\n");
        free(mbr);
        exit(1);
    }

    int missing_signature = mbr[MBR_SIGN_OFFSET] != (MBR_SIGNATURE & 0xff) ||
                            mbr[MBR_SIGN_OFFSET + 1] != (MBR_SIGNATURE >> 8);
    if (missing_signature)
        dprintf(2, "mbedit: no MBR signature; 'w' will add it\n");

    printf("Current MBR partition table:\n");
    print_parts(parts);

    int modified = missing_signature;
    char *line;

    while (1) {
        printf("mbr> ");
        line = read_line();
        if (!line)
            break; // EOF or error

        if (strcmp(line, "p") == 0) {
            print_parts(parts);
        } else if (strcmp(line, "q") == 0) {
            free(line);
            break;
        } else if (strcmp(line, "w") == 0) {
            if (modified) {
                if (write_mbr(fd, mbr, parts) == 0) {
                    printf("MBR written. Reloading partitions...\n");
                    close(fd);
                    if ((stat.mode & S_IFMT) == S_IFBLK) {
                        int reload_result = reload_partition((void *)dev);
                        if (reload_result < 0) {
                            dprintf(2,
                                    "mbedit: partition reload failed (%d); reboot before using the "
                                    "new table.\n",
                                    reload_result);
                            exit(1);
                        }
                    }
                    printf("Done.\n");
                    exit(0);
                } else {
                    dprintf(2, "mbedit: write failed\n");
                }
            } else {
                printf("No changes to write.\n");
            }
            free(line);
            break;
        } else if (line[0] == 't' || line[0] == 'b' || line[0] == 's' || line[0] == 'c') {
            int part;
            unsigned int val;
            int n;

            if (line[0] == 't') {
                n = sscanf(line, "t %d %i", &part, &val);
                if (n == 2 && part >= 1 && part <= 4) {
                    parts[part - 1].type = (uint8_t)val;
                    modified = 1;
                    printf("Partition %d type set to 0x%x\n", part, val);
                } else {
                    printf("Usage: t <part(1-4)> <hex_type>\n");
                }
            } else if (line[0] == 'b') {
                n = sscanf(line, "b %d %i", &part, &val);
                if (n == 2 && part >= 1 && part <= 4 && (val == 0 || val == 1)) {
                    parts[part - 1].boot_flag = val ? 0x80 : 0x00;
                    modified = 1;
                    printf("Partition %d boot flag set to %s\n", part, val ? "active" : "inactive");
                } else {
                    printf("Usage: b <part(1-4)> <0|1>\n");
                }
            } else if (line[0] == 's') {
                unsigned int lba;
                n = sscanf(line, "s %d %i", &part, &lba);
                if (n == 2 && part >= 1 && part <= 4) {
                    parts[part - 1].start_lba = lba;
                    modified = 1;
                    printf("Partition %d start LBA set to %u\n", part, lba);
                } else {
                    printf("Usage: s <part(1-4)> <start_lba>\n");
                }
            } else if (line[0] == 'c') {
                unsigned int sectors;
                n = sscanf(line, "c %d %i", &part, &sectors);
                if (n == 2 && part >= 1 && part <= 4) {
                    parts[part - 1].sectors = sectors;
                    modified = 1;
                    printf("Partition %d sector count set to %u\n", part, sectors);
                } else {
                    printf("Usage: c <part(1-4)> <sectors>\n");
                }
            }
        } else {
            printf("Commands:\n");
            printf("  p                    - print partition table\n");
            printf("  t <part> <hex_type>  - change partition type\n");
            printf("  b <part> <0|1>       - change boot flag (1 = active)\n");
            printf("  s <part> <start_lba> - change starting LBA (decimal)\n");
            printf("  c <part> <sectors>   - change number of sectors (decimal)\n");
            printf("  w                    - write changes and quit\n");
            printf("  q                    - quit without saving\n");
        }

        free(line);
    }

    free(mbr);
    close(fd);
    exit(0);
}
