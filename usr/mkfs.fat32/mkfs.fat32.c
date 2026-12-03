/* A small FAT32 formatter for a partition or a pre-sized regular file.
 * The volume boot record is written last, after the FAT and root directory. */
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define RESERVED_SECTORS 32U
#define FAT_COPIES 2U
#define MIN_FAT32_CLUSTERS 65525U
#define MAX_FAT32_CLUSTERS 0x0fffffeeU
#define IO_BYTES 65536U

typedef struct {
    /* Calculated FAT32 geometry; this is never written as a disk struct. */
    uint32_t bytes_per_sector, sectors_per_cluster, total_sectors;
    uint32_t fat_sectors, data_start, cluster_count;
} layout_t;

static void put16(uint8_t *at, uint16_t value)
{
    at[0] = value;
    at[1] = value >> 8;
}

static void put32(uint8_t *at, uint32_t value)
{
    put16(at, value);
    put16(at + 2, value >> 16);
}

static int exact_write(int fd, uint64_t offset, const void *data, size_t size)
{
    if (offset > INT64_MAX || size > INT64_MAX - offset ||
        lseek(fd, (off_t)offset, SEEK_SET) != (off_t)offset)
        return -1;
    const uint8_t *cursor = data;
    while (size) {
        ssize_t done = write(fd, cursor, size);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0)
            return -1;
        cursor += done;
        size -= (size_t)done;
    }
    return 0;
}

static int zero_sectors(int fd, uint64_t first, uint64_t count, uint32_t sector_size)
{
    uint8_t *zeros = calloc(1, IO_BYTES);
    if (!zeros)
        return -1;
    uint64_t each = IO_BYTES / sector_size;
    while (count) {
        uint64_t take = count < each ? count : each;
        if (exact_write(fd, first * sector_size, zeros, (size_t)(take * sector_size)) < 0) {
            free(zeros);
            return -1;
        }
        first += take;
        count -= take;
    }
    free(zeros);
    return 0;
}

static int compute_layout(uint64_t device_bytes, uint32_t sector_size, layout_t *out)
{
    if (sector_size != 512 && sector_size != 4096)
        return -1;
    if (device_bytes % sector_size)
        return -1;
    uint64_t total = device_bytes / sector_size;
    if (total > UINT32_MAX || total < RESERVED_SECTORS + 4)
        return -1;
    for (uint32_t spc = 1; spc * sector_size <= 32768; spc *= 2) {
        /* Find the least FAT size able to hold all data-cluster entries. */
        uint64_t lo = 1, hi = (total - RESERVED_SECTORS) / FAT_COPIES;
        while (lo < hi) {
            uint64_t mid = lo + (hi - lo) / 2;
            uint64_t data = total - RESERVED_SECTORS - FAT_COPIES * mid;
            uint64_t clusters = data / spc;
            uint64_t need = ((clusters + 2) * 4 + sector_size - 1) / sector_size;
            if (mid >= need)
                hi = mid;
            else
                lo = mid + 1;
        }
        uint64_t fat_sectors = lo;
        uint64_t data_start = RESERVED_SECTORS + FAT_COPIES * fat_sectors;
        uint64_t clusters = (total - data_start) / spc;
        if (clusters < MIN_FAT32_CLUSTERS || clusters > MAX_FAT32_CLUSTERS ||
            fat_sectors > UINT32_MAX || fat_sectors * sector_size < (clusters + 2) * 4)
            continue;
        out->bytes_per_sector = sector_size;
        out->sectors_per_cluster = spc;
        out->total_sectors = (uint32_t)total;
        out->fat_sectors = fat_sectors;
        out->data_start = data_start;
        out->cluster_count = clusters;
        return 0;
    }
    return -1;
}

static int parse_label(const char *input, char label[11])
{
    memset(label, ' ', 11);
    if (!input) {
        memcpy(label, "NO NAME", 7);
        return 0;
    }
    size_t size = strlen(input);
    if (!size || size > 11)
        return -1;
    for (size_t i = 0; i < size; i++) {
        char c = input[i];
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'))
            return -1;
        label[i] = c;
    }
    return 0;
}

static void make_boot(uint8_t *boot, const layout_t *l, const char label[11])
{
    memset(boot, 0, l->bytes_per_sector);
    boot[0] = 0xeb;
    boot[1] = 0x58;
    boot[2] = 0x90;
    memcpy(boot + 3, "OSX64   ", 8);
    put16(boot + 11, l->bytes_per_sector);
    boot[13] = l->sectors_per_cluster;
    put16(boot + 14, RESERVED_SECTORS);
    boot[16] = FAT_COPIES;
    boot[21] = 0xf8;
    put16(boot + 24, 63);
    put16(boot + 26, 255);
    put32(boot + 32, l->total_sectors);
    put32(boot + 36, l->fat_sectors);
    put32(boot + 44, 2); /* Root directory starts in cluster 2. */
    put16(boot + 48, 1); /* FSInfo. */
    put16(boot + 50, 6); /* Backup boot record. */
    boot[64] = 0x80;
    boot[66] = 0x29;
    put32(boot + 67, (uint32_t)time(NULL));
    memcpy(boot + 71, label, 11);
    memcpy(boot + 82, "FAT32   ", 8);
    boot[510] = 0x55;
    boot[511] = 0xaa;
}

static void make_fsinfo(uint8_t *info, const layout_t *l)
{
    memset(info, 0, l->bytes_per_sector);
    put32(info, 0x41615252);
    put32(info + 484, 0x61417272);
    put32(info + 488, l->cluster_count - 1);
    put32(info + 492, 3);
    put32(info + 508, 0xaa550000);
}

static int format_volume(int fd, const layout_t *l, const char label[11])
{
    uint32_t bps = l->bytes_per_sector;
    uint8_t *sector = malloc(bps);
    if (!sector)
        return -1;
    int result = -1;
    fprintf(stderr, "mkfs.fat32: clearing reserved sectors\n");
    if (zero_sectors(fd, 0, RESERVED_SECTORS, bps) < 0)
        goto done;
    fprintf(stderr, "mkfs.fat32: clearing FATs (%" PRIu32 " sectors each)\n", l->fat_sectors);
    if (zero_sectors(fd, RESERVED_SECTORS, (uint64_t)FAT_COPIES * l->fat_sectors, bps) < 0)
        goto done;
    fprintf(stderr, "mkfs.fat32: initializing root directory\n");
    if (zero_sectors(fd, l->data_start, l->sectors_per_cluster, bps) < 0)
        goto done;
    memset(sector, 0, bps);
    put32(sector, 0x0ffffff8);
    put32(sector + 4, 0xffffffff);
    put32(sector + 8, 0x0fffffff);
    for (uint32_t copy = 0; copy < FAT_COPIES; copy++)
        if (exact_write(fd, (uint64_t)(RESERVED_SECTORS + copy * l->fat_sectors) * bps, sector,
                        bps) < 0)
            goto done;
    memset(sector, 0, bps);
    memcpy(sector, label, 11);
    sector[11] = 0x08; /* Volume label directory entry. */
    if (exact_write(fd, (uint64_t)l->data_start * bps, sector, bps) < 0)
        goto done;
    make_fsinfo(sector, l);
    if (exact_write(fd, (uint64_t)7 * bps, sector, bps) < 0 ||
        exact_write(fd, (uint64_t)1 * bps, sector, bps) < 0)
        goto done;
    make_boot(sector, l, label);
    if (exact_write(fd, (uint64_t)6 * bps, sector, bps) < 0 ||
        exact_write(fd, 0, sector, bps) < 0 || fsync(fd) < 0)
        goto done;
    result = 0;
done:
    free(sector);
    return result;
}

int main(int argc, char **argv)
{
    const char *path = NULL, *label_arg = NULL;
    if (argc == 2)
        path = argv[1];
    else if (argc == 4 && !strcmp(argv[1], "-n")) {
        label_arg = argv[2];
        path = argv[3];
    } else {
        fputs("usage: mkfs.fat32 [-n LABEL] partition-or-file\n", stderr);
        return 2;
    }
    char label[11];
    if (parse_label(label_arg, label) < 0) {
        fputs("mkfs.fat32: label must contain 1-11 ASCII letters, digits or _\n", stderr);
        return 2;
    }
    int fd = open(path, O_RDWR);
    if (fd < 0) {
        perror("mkfs.fat32: open");
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || (!S_ISBLK(st.st_mode) && !S_ISREG(st.st_mode)) || st.st_size <= 0) {
        fputs("mkfs.fat32: target must be a sized partition or regular file\n", stderr);
        close(fd);
        return 1;
    }
    /* Current block naming uses sd<letters> for disks and appends a decimal
     * partition number. Refuse a whole disk before its MBR/GPT is touched. */
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    size_t name_length = strlen(base);
    if (S_ISBLK(st.st_mode) &&
        (!name_length || base[name_length - 1] < '0' || base[name_length - 1] > '9')) {
        fputs("mkfs.fat32: specify a partition, not a whole disk\n", stderr);
        close(fd);
        return 1;
    }
    uint32_t bps = S_ISBLK(st.st_mode) ? st.st_blksize : 512;
    layout_t layout;
    if (compute_layout(st.st_size, bps, &layout) < 0) {
        fputs("mkfs.fat32: unsupported size or logical sector size\n", stderr);
        close(fd);
        return 1;
    }
    fprintf(stderr,
            "mkfs.fat32: %" PRIu32 " sectors, %" PRIu32 " bytes/sector, %" PRIu32
            " sectors/cluster, %" PRIu32 " clusters\n",
            layout.total_sectors, bps, layout.sectors_per_cluster, layout.cluster_count);
    int result = format_volume(fd, &layout, label);
    if (close(fd) < 0)
        result = -1;
    if (result < 0) {
        perror("mkfs.fat32: format");
        return 1;
    }
    fputs("mkfs.fat32: complete\n", stderr);
    return 0;
}
