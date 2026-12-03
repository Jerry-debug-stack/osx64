/* GPT editor: whole-sector writes, backup table first, then primary table. */
#include <errno.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <fcntl.h>

#define MAX_ENTRIES 1024U
#define MAX_ARRAY_BYTES (1024U * 1024U)

extern int __os_sys_getrandom(void *, size_t);
extern int __os_sys_reload_partition(char *);

typedef struct {
    char signature[8];
    uint32_t revision, size, crc, reserved;
    uint64_t here, other, first, last;
    uint8_t disk_guid[16];
    uint64_t entries_lba;
    uint32_t entries_count, entry_size, entries_crc;
} __attribute__((packed)) header_t;

typedef struct {
    uint8_t type_guid[16], unique_guid[16];
    uint64_t first, last, attributes;
} __attribute__((packed)) entry_t;

_Static_assert(sizeof(header_t) == 92, "GPT header layout");
_Static_assert(sizeof(entry_t) == 56, "GPT partition prefix layout");

static const uint8_t linux_guid[16] = {0xaf, 0x3d, 0xc6, 0x0f, 0x83, 0x84, 0x72, 0x47,
                                       0x8e, 0x79, 0x3d, 0x69, 0xd8, 0x47, 0x7d, 0xe4};
static const uint8_t esp_guid[16] = {0x28, 0x73, 0x2a, 0xc1, 0x1f, 0xf8, 0xd2, 0x11,
                                     0xba, 0x4b, 0x00, 0xa0, 0xc9, 0x3e, 0xc9, 0x3b};

static uint32_t crc32(const void *buffer, size_t length)
{
    const uint8_t *bytes = buffer;
    uint32_t crc = ~0U;
    while (length--) {
        crc ^= *bytes++;
        for (unsigned int bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xedb88320U : 0);
    }
    return ~crc;
}

static int random_guid(uint8_t guid[16])
{
    if (__os_sys_getrandom(guid, 16) != 16)
        return -1;
    guid[7] = (guid[7] & 15) | 0x40;
    guid[8] = (guid[8] & 0x3f) | 0x80;
    return 0;
}

static int exact_io(int fd, uint64_t offset, void *data, size_t size, int write_out)
{
    if (offset > INT64_MAX || size > INT64_MAX - offset ||
        lseek(fd, (off_t)offset, SEEK_SET) != (off_t)offset)
        return -1;
    uint8_t *cursor = data;
    while (size) {
        ssize_t n = write_out ? write(fd, cursor, size) : read(fd, cursor, size);
        if (n <= 0)
            return -1;
        cursor += n;
        size -= (size_t)n;
    }
    return 0;
}

static int empty_guid(const uint8_t *guid)
{
    for (unsigned int i = 0; i < 16; i++)
        if (guid[i])
            return 0;
    return 1;
}

static int parse_number(const char *text, uint64_t *value)
{
    if (!text || !*text || *text == '-')
        return -1;
    char *end;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 0);
    if (errno || *end)
        return -1;
    *value = (uint64_t)parsed;
    return 0;
}

static int valid_entries(const uint8_t *array, const header_t *hdr)
{
    for (uint32_t i = 0; i < hdr->entries_count; i++) {
        const entry_t *a = (const entry_t *)(array + (size_t)i * hdr->entry_size);
        if (empty_guid(a->type_guid))
            continue;
        if (empty_guid(a->unique_guid) || a->first < hdr->first || a->last > hdr->last ||
            a->first > a->last)
            return -1;
        for (uint32_t j = 0; j < i; j++) {
            const entry_t *b = (const entry_t *)(array + (size_t)j * hdr->entry_size);
            if (!empty_guid(b->type_guid) && ((a->first <= b->last && b->first <= a->last) ||
                                              memcmp(a->unique_guid, b->unique_guid, 16) == 0))
                return -1;
        }
    }
    return 0;
}

static int load_table(int fd, uint64_t block_size, uint64_t blocks, uint64_t at, header_t *hdr,
                      uint8_t **array_out)
{
    uint8_t *sector = malloc(block_size);
    if (!sector)
        return -1;
    int result = -1;
    if (exact_io(fd, at * block_size, sector, block_size, 0) < 0)
        goto done;
    memcpy(hdr, sector, sizeof(*hdr));
    uint32_t expected = hdr->crc;
    ((header_t *)sector)->crc = 0;
    if (memcmp(hdr->signature, "EFI PART", 8) || hdr->revision != 0x10000 ||
        hdr->size != sizeof(*hdr) || hdr->reserved || crc32(sector, hdr->size) != expected ||
        hdr->here != at || hdr->other != (at == 1 ? blocks - 1 : 1) || hdr->entries_count == 0 ||
        hdr->entries_count > MAX_ENTRIES || hdr->entry_size < 128 || hdr->entry_size > 4096 ||
        (hdr->entry_size & (hdr->entry_size - 1)) != 0)
        goto done;
    uint64_t bytes = (uint64_t)hdr->entries_count * hdr->entry_size;
    uint64_t sectors = (bytes + block_size - 1) / block_size;
    if (bytes < 16384 || bytes > MAX_ARRAY_BYTES || hdr->first < 2 + sectors ||
        hdr->last >= blocks - 1 - sectors || hdr->first > hdr->last || hdr->entries_lba >= blocks ||
        sectors > blocks - hdr->entries_lba ||
        (at == 1 && (hdr->entries_lba <= 1 || hdr->entries_lba + sectors > hdr->first)) ||
        (at != 1 && (hdr->entries_lba <= hdr->last || hdr->entries_lba + sectors > at)))
        goto done;
    uint8_t *array = malloc((size_t)(sectors * block_size));
    if (!array)
        goto done;
    if (exact_io(fd, hdr->entries_lba * block_size, array, (size_t)(sectors * block_size), 0) < 0 ||
        crc32(array, (size_t)bytes) != hdr->entries_crc || valid_entries(array, hdr) < 0) {
        free(array);
        goto done;
    }
    *array_out = array;
    result = 0;
done:
    free(sector);
    return result;
}

static int protective_mbr(int fd, uint64_t block_size)
{
    uint8_t *sector = malloc(block_size);
    if (!sector)
        return 0;
    int valid = exact_io(fd, 0, sector, block_size, 0) == 0 && sector[510] == 0x55 &&
                sector[511] == 0xaa && sector[446 + 4] == 0xee;
    free(sector);
    return valid;
}

static void fill_header(uint8_t *sector, uint64_t block_size, uint64_t here, uint64_t other,
                        uint64_t entries_lba, const header_t *layout, const uint8_t *array)
{
    memset(sector, 0, block_size);
    header_t *hdr = (header_t *)sector;
    memcpy(hdr->signature, "EFI PART", 8);
    hdr->revision = 0x10000;
    hdr->size = sizeof(*hdr);
    hdr->here = here;
    hdr->other = other;
    hdr->first = layout->first;
    hdr->last = layout->last;
    memcpy(hdr->disk_guid, layout->disk_guid, 16);
    hdr->entries_lba = entries_lba;
    hdr->entries_count = layout->entries_count;
    hdr->entry_size = layout->entry_size;
    hdr->entries_crc = crc32(array, (size_t)hdr->entries_count * hdr->entry_size);
    hdr->crc = crc32(sector, sizeof(*hdr));
}

static int write_table(int fd, uint64_t block_size, uint64_t blocks, const header_t *layout,
                       const uint8_t *array, int initialize)
{
    uint64_t bytes = (uint64_t)layout->entries_count * layout->entry_size;
    uint64_t sectors = (bytes + block_size - 1) / block_size;
    uint64_t backup_table = blocks - 1 - sectors;
    uint8_t *sector = malloc(block_size);
    uint8_t *padded = calloc((size_t)sectors, (size_t)block_size);
    if (!sector || !padded) {
        free(sector);
        free(padded);
        return -1;
    }
    memcpy(padded, array, (size_t)bytes);
    int result = -1;
    if (exact_io(fd, backup_table * block_size, padded, (size_t)(sectors * block_size), 1) < 0)
        goto done;
    fill_header(sector, block_size, blocks - 1, 1, backup_table, layout, array);
    if (exact_io(fd, (blocks - 1) * block_size, sector, block_size, 1) < 0 || fsync(fd) < 0)
        goto done;
    if (exact_io(fd, 2 * block_size, padded, (size_t)(sectors * block_size), 1) < 0)
        goto done;
    fill_header(sector, block_size, 1, blocks - 1, 2, layout, array);
    if (exact_io(fd, block_size, sector, block_size, 1) < 0 || fsync(fd) < 0)
        goto done;
    if (initialize) {
        if (exact_io(fd, 0, sector, block_size, 0) < 0)
            goto done;
        memset(sector + 446, 0, block_size - 446);
        sector[446 + 4] = 0xee;
        sector[446 + 8] = 1;
        uint32_t covered = blocks - 1 > UINT32_MAX ? UINT32_MAX : (uint32_t)(blocks - 1);
        memcpy(sector + 446 + 12, &covered, 4);
        sector[510] = 0x55;
        sector[511] = 0xaa;
        if (exact_io(fd, 0, sector, block_size, 1) < 0 || fsync(fd) < 0)
            goto done;
    }
    result = 0;
done:
    free(padded);
    free(sector);
    return result;
}

static void print_table(const header_t *hdr, const uint8_t *array)
{
    printf("Usable LBA: %" PRIu64 "..%" PRIu64 "\n", hdr->first, hdr->last);
    printf("Num  Start LBA  End LBA  Type   BIOS boot\n");
    for (uint32_t i = 0; i < hdr->entries_count; i++) {
        const entry_t *entry = (const entry_t *)(array + (size_t)i * hdr->entry_size);
        if (empty_guid(entry->type_guid))
            continue;
        const char *type = memcmp(entry->type_guid, linux_guid, 16) == 0 ? "linux"
                           : memcmp(entry->type_guid, esp_guid, 16) == 0 ? "esp"
                                                                         : "other";
        printf("%u  %" PRIu64 "  %" PRIu64 "  %s  %s\n", i + 1, entry->first, entry->last, type,
               (entry->attributes & 4) ? "yes" : "no");
    }
}

static void usage(void)
{
    fputs("usage: gptedit DISK print | init | add START_LBA END_LBA [linux|esp] | delete NUMBER | "
          "boot NUMBER 0|1\n",
          stderr);
    fputs(
        "init replaces the partition table; all LBA values are decimal unless prefixed with 0x.\n",
        stderr);
}

int main(int argc, char **argv)
{
    if (argc < 3) {
        usage();
        return 2;
    }
    int edit = strcmp(argv[2], "print") != 0;
    int fd = open(argv[1], edit ? O_RDWR : O_RDONLY);
    if (fd < 0) {
        perror(argv[1]);
        return 1;
    }
    struct stat st;
    if (fstat(fd, &st) < 0 || (!S_ISBLK(st.st_mode) && !S_ISREG(st.st_mode)) || st.st_size <= 0) {
        fputs("gptedit: expected a disk or regular image file\n", stderr);
        close(fd);
        return 1;
    }
    uint64_t block_size = S_ISBLK(st.st_mode) ? st.st_blksize : 512;
    uint64_t blocks = (uint64_t)st.st_size / block_size;
    if ((block_size != 512 && block_size != 4096) || (uint64_t)st.st_size % block_size ||
        blocks < 4096) {
        fputs("gptedit: unsupported logical sector size or disk size\n", stderr);
        close(fd);
        return 1;
    }
    header_t hdr = {0};
    uint8_t *array = NULL;
    int initialize = strcmp(argv[2], "init") == 0;
    if (initialize) {
        if (argc != 3) {
            usage();
            close(fd);
            return 2;
        }
        hdr.entries_count = 128;
        hdr.entry_size = 128;
        uint64_t table_sectors = 16384 / block_size;
        hdr.first = 2 + table_sectors;
        hdr.last = blocks - 2 - table_sectors;
        array = calloc(1, 16384);
        if (!array || random_guid(hdr.disk_guid) < 0) {
            fputs("gptedit: cannot create disk GUID\n", stderr);
            free(array);
            close(fd);
            return 1;
        }
    } else {
        if (!protective_mbr(fd, block_size)) {
            fputs("gptedit: no protective MBR; refusing stale GPT data\n", stderr);
            close(fd);
            return 1;
        }
        int primary = load_table(fd, block_size, blocks, 1, &hdr, &array);
        if (primary < 0) {
            if (load_table(fd, block_size, blocks, blocks - 1, &hdr, &array) < 0) {
                fputs("gptedit: neither GPT table is valid\n", stderr);
                close(fd);
                return 1;
            }
            fputs("gptedit: primary invalid, using backup\n", stderr);
        } else {
            header_t other;
            uint8_t *other_array = NULL;
            if (load_table(fd, block_size, blocks, blocks - 1, &other, &other_array) < 0) {
                fputs("gptedit: backup invalid; a write will repair it\n", stderr);
            } else {
                size_t bytes = (size_t)hdr.entries_count * hdr.entry_size;
                int disagree = hdr.first != other.first || hdr.last != other.last ||
                               hdr.entries_count != other.entries_count ||
                               hdr.entry_size != other.entry_size ||
                               memcmp(hdr.disk_guid, other.disk_guid, 16) != 0 ||
                               memcmp(array, other_array, bytes) != 0;
                free(other_array);
                if (disagree && edit) {
                    fputs("gptedit: valid GPT copies disagree; refusing edit\n", stderr);
                    free(array);
                    close(fd);
                    return 1;
                }
                if (disagree)
                    fputs("gptedit: warning: valid GPT copies disagree\n", stderr);
            }
        }
    }
    int result = 0;
    if (strcmp(argv[2], "print") == 0 && argc == 3) {
        print_table(&hdr, array);
    } else if (!initialize && strcmp(argv[2], "add") == 0 && (argc == 5 || argc == 6)) {
        uint64_t first, last;
        const uint8_t *type = linux_guid;
        if (argc == 6) {
            if (!strcmp(argv[5], "esp"))
                type = esp_guid;
            else if (strcmp(argv[5], "linux"))
                result = 2;
        }
        if (parse_number(argv[3], &first) < 0 || parse_number(argv[4], &last) < 0 ||
            first < hdr.first || last > hdr.last || first > last)
            result = 2;
        entry_t *slot = NULL;
        for (uint32_t i = 0; !result && i < hdr.entries_count; i++) {
            entry_t *entry = (entry_t *)(array + (size_t)i * hdr.entry_size);
            if (empty_guid(entry->type_guid)) {
                if (!slot)
                    slot = entry;
            } else if (first <= entry->last && entry->first <= last) {
                result = 2;
            }
        }
        if (!slot)
            result = 2;
        if (!result) {
            memset(slot, 0, hdr.entry_size);
            memcpy(slot->type_guid, type, 16);
            if (random_guid(slot->unique_guid) < 0)
                result = 1;
            slot->first = first;
            slot->last = last;
        }
    } else if (!initialize && (!strcmp(argv[2], "delete") || !strcmp(argv[2], "boot"))) {
        uint64_t number;
        int boot = !strcmp(argv[2], "boot");
        if (argc != (boot ? 5 : 4) || parse_number(argv[3], &number) < 0 || number == 0 ||
            number > hdr.entries_count || (boot && strcmp(argv[4], "0") && strcmp(argv[4], "1"))) {
            result = 2;
        } else {
            entry_t *entry = (entry_t *)(array + (number - 1) * hdr.entry_size);
            if (empty_guid(entry->type_guid))
                result = 2;
            else if (boot) {
                if (argv[4][0] == '1')
                    entry->attributes |= 4;
                else
                    entry->attributes &= ~4ULL;
            } else
                memset(entry, 0, hdr.entry_size);
        }
    } else if (!initialize) {
        result = 2;
    }
    if (result == 2)
        usage();
    else if (result == 1)
        fputs("gptedit: random GUID unavailable\n", stderr);
    if (result == 0 && edit) {
        if (valid_entries(array, &hdr) < 0 ||
            write_table(fd, block_size, blocks, &hdr, array, initialize) < 0) {
            fputs("gptedit: write or flush failed; inspect both GPT copies before retrying\n",
                  stderr);
            result = 1;
        } else {
            puts("GPT written and flushed.");
        }
    }
    free(array);
    close(fd);
    if (result == 0 && edit && S_ISBLK(st.st_mode)) {
        int reload = __os_sys_reload_partition(argv[1]);
        if (reload < 0) {
            fprintf(stderr, "gptedit: reload failed (%d); reboot before using new partitions\n",
                    reload);
            result = 1;
        }
    }
    return result;
}
