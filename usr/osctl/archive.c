#include "archive.h"
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "vendor/miniz/miniz_tinfl.h"

#define TAR_BLOCK 512U
#define MAX_ARCHIVE_BYTES (96U * 1024U * 1024U)
#define MAX_ENTRY_BYTES (16U * 1024U * 1024U)
#define MAX_ENTRIES 1024U
#define GZIP_INPUT 4096U
#define GZIP_WINDOW TINFL_LZ_DICT_SIZE

typedef struct archive_reader {
    /* Source stream and pending gzip input. */
    int fd;
    int gzip;
    int finished;
    uint8_t input[GZIP_INPUT];
    size_t input_at, input_end;
    /* Sliding deflate window and decompressor ownership. */
    uint8_t window[GZIP_WINDOW];
    size_t window_at, pending_at, pending_end;
    tinfl_decompressor *inflater;
    /* Integrity and delivered-byte accounting. */
    uint32_t crc;
    uint64_t produced;
    uint64_t delivered;
} archive_reader_t;

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void)
{
    if (crc_ready)
        return;
    for (unsigned i = 0; i < 256; i++) {
        uint32_t value = i;
        for (unsigned bit = 0; bit < 8; bit++)
            value = value & 1 ? (value >> 1) ^ 0xedb88320U : value >> 1;
        crc_table[i] = value;
    }
    crc_ready = 1;
}

static uint32_t crc_add(uint32_t crc, const uint8_t *data, size_t length)
{
    for (size_t i = 0; i < length; i++)
        crc = crc_table[(crc ^ data[i]) & 255] ^ (crc >> 8);
    return crc;
}

static int source_fill(archive_reader_t *reader)
{
    if (reader->input_at < reader->input_end)
        return 1;
    ssize_t size = read(reader->fd, (char *)reader->input, sizeof(reader->input));
    if (size <= 0)
        return size == 0 ? 0 : -1;
    reader->input_at = 0;
    reader->input_end = (size_t)size;
    return 1;
}

static int source_byte(archive_reader_t *reader, uint8_t *value)
{
    int result = source_fill(reader);
    if (result <= 0)
        return -1;
    *value = reader->input[reader->input_at++];
    return 0;
}

static int gzip_header(archive_reader_t *reader)
{
    uint8_t head[10];
    uint32_t crc = 0xffffffffU;
    for (unsigned i = 0; i < sizeof(head); i++) {
        if (source_byte(reader, &head[i]))
            return -1;
        crc = crc_add(crc, &head[i], 1);
    }
    if (head[0] != 0x1f || head[1] != 0x8b || head[2] != 8 || (head[3] & 0xe0))
        return -1;
    unsigned flags = head[3];
    unsigned remaining = 0;
    if (flags & 4) {
        uint8_t lo, hi;
        if (source_byte(reader, &lo) || source_byte(reader, &hi))
            return -1;
        crc = crc_add(crc, &lo, 1);
        crc = crc_add(crc, &hi, 1);
        remaining = lo | (unsigned)hi << 8;
        while (remaining--) {
            uint8_t byte;
            if (source_byte(reader, &byte))
                return -1;
            crc = crc_add(crc, &byte, 1);
        }
    }
    for (unsigned bit = 3; bit <= 4; bit++) {
        if (!(flags & (1U << bit)))
            continue;
        unsigned count = 0;
        uint8_t byte;
        do {
            if (++count > 4096 || source_byte(reader, &byte))
                return -1;
            crc = crc_add(crc, &byte, 1);
        } while (byte);
    }
    if (flags & 2) {
        uint8_t lo, hi;
        if (source_byte(reader, &lo) || source_byte(reader, &hi) ||
            ((crc ^ 0xffffffffU) & 0xffff) != (lo | (unsigned)hi << 8))
            return -1;
    }
    reader->crc = 0xffffffffU;
    return 0;
}

static int gzip_finish(archive_reader_t *reader)
{
    uint8_t trailer[8];
    for (unsigned i = 0; i < sizeof(trailer); i++)
        if (source_byte(reader, &trailer[i]))
            return -1;
    uint32_t crc = (uint32_t)trailer[0] | (uint32_t)trailer[1] << 8 | (uint32_t)trailer[2] << 16 |
                   (uint32_t)trailer[3] << 24;
    uint32_t size = (uint32_t)trailer[4] | (uint32_t)trailer[5] << 8 | (uint32_t)trailer[6] << 16 |
                    (uint32_t)trailer[7] << 24;
    if (crc != (reader->crc ^ 0xffffffffU) || size != reader->produced || source_fill(reader) != 0)
        return -1;
    reader->finished = 1;
    return 0;
}

/* Return a contiguous decoded span. Its storage is reused by the next call
 * only after the caller consumes this span. */
static int gzip_span(archive_reader_t *reader, const uint8_t **bytes, size_t *length)
{
    if (reader->pending_at < reader->pending_end) {
        *bytes = reader->window + reader->pending_at;
        *length = reader->pending_end - reader->pending_at;
        return 1;
    }
    if (reader->finished)
        return 0;
    if (reader->window_at == GZIP_WINDOW)
        reader->window_at = 0;
    for (;;) {
        int filled = source_fill(reader);
        if (filled <= 0)
            return -1;
        size_t input = reader->input_end - reader->input_at;
        size_t output = GZIP_WINDOW - reader->window_at;
        size_t start = reader->window_at;
        tinfl_status status = tinfl_decompress(reader->inflater, reader->input + reader->input_at,
                                               &input, reader->window, reader->window + start,
                                               &output, TINFL_FLAG_HAS_MORE_INPUT);
        reader->input_at += input;
        reader->window_at += output;
        if (reader->produced + output > MAX_ARCHIVE_BYTES)
            return -1;
        reader->produced += output;
        reader->crc = crc_add(reader->crc, reader->window + start, output);
        reader->pending_at = start;
        reader->pending_end = reader->window_at;
        if (status == TINFL_STATUS_DONE) {
            if (gzip_finish(reader))
                return -1;
        } else if (status != TINFL_STATUS_NEEDS_MORE_INPUT &&
                   status != TINFL_STATUS_HAS_MORE_OUTPUT) {
            return -1;
        }
        if (output) {
            *bytes = reader->window + start;
            *length = output;
            return 1;
        }
        if (reader->finished)
            return 0;
        if (!input)
            return -1;
        if (reader->window_at == GZIP_WINDOW)
            reader->window_at = 0;
    }
}

static int archive_read(archive_reader_t *reader, uint8_t *out, size_t count)
{
    if (reader->delivered + count > MAX_ARCHIVE_BYTES)
        return -1;
    size_t done = 0;
    while (done < count) {
        if (!reader->gzip) {
            ssize_t size = read(reader->fd, (char *)out + done, count - done);
            if (size < 0)
                return -1;
            if (!size)
                break;
            done += (size_t)size;
        } else {
            const uint8_t *span;
            size_t available;
            int result = gzip_span(reader, &span, &available);
            if (result < 0)
                return -1;
            if (!result)
                break;
            size_t take = count - done < available ? count - done : available;
            memcpy(out + done, span, take);
            reader->pending_at += take;
            done += take;
        }
    }
    reader->delivered += done;
    return (int)done;
}

static int archive_exact(archive_reader_t *reader, uint8_t *out, size_t count)
{
    return archive_read(reader, out, count) == (int)count ? 0 : -1;
}

static int archive_open(archive_reader_t *reader, const char *source)
{
    memset(reader, 0, sizeof(*reader));
    reader->fd = open(source, O_RDONLY, 0);
    if (reader->fd < 0)
        return -1;
    uint8_t magic[2];
    if (read(reader->fd, (char *)magic, 2) != 2 || lseek(reader->fd, 0, SEEK_SET) != 0)
        return -1;
    reader->gzip = magic[0] == 0x1f && magic[1] == 0x8b;
    if (reader->gzip) {
        reader->inflater = malloc(sizeof(*reader->inflater));
        if (!reader->inflater || gzip_header(reader))
            return -1;
        tinfl_init(reader->inflater);
    }
    return 0;
}

static int tar_number(const uint8_t *field, size_t length, uint32_t *value)
{
    size_t at = 0;
    while (at < length && (field[at] == ' ' || !field[at]))
        at++;
    uint32_t number = 0;
    int digits = 0;
    while (at < length && field[at] >= '0' && field[at] <= '7') {
        if (number > (UINT32_MAX - 7) / 8)
            return -1;
        number = number * 8 + field[at++] - '0';
        digits = 1;
    }
    while (at < length && (field[at] == ' ' || !field[at]))
        at++;
    if (!digits || at != length)
        return -1;
    *value = number;
    return 0;
}

static int tar_path(const uint8_t *header, int directory, char *path, size_t capacity)
{
    size_t length = 0;
    while (length < 100 && header[length])
        length++;
    if (length == 100 || length < 3 || memcmp(header, "os/", 3) != 0)
        return -1;
    for (unsigned i = 345; i < 500; i++)
        if (header[i])
            return -1;
    if (directory && header[length - 1] == '/')
        length--;
    if (length == 2 && directory) {
        path[0] = 0;
        return 0;
    }
    if (length < 4 || length - 3 >= capacity)
        return -1;
    size_t start = 0;
    for (size_t i = 0; i <= length; i++) {
        if (i != length && header[i] != '/') {
            if (header[i] < 0x21 || header[i] > 0x7e || header[i] == '\\')
                return -1;
            continue;
        }
        size_t n = i - start;
        if (!n || (n == 1 && header[start] == '.') ||
            (n == 2 && header[start] == '.' && header[start + 1] == '.'))
            return -1;
        start = i + 1;
    }
    memcpy(path, header + 3, length - 3);
    path[length - 3] = 0;
    return 0;
}

static int tar_entry(const uint8_t *header, char *relative, uint32_t *size, uint32_t *mode,
                     int *directory)
{
    uint32_t checksum;
    if (memcmp(header + 257, "ustar", 5) != 0 || tar_number(header + 148, 8, &checksum) ||
        tar_number(header + 124, 12, size) || tar_number(header + 100, 8, mode))
        return -1;
    uint32_t calculated = 0;
    for (unsigned i = 0; i < TAR_BLOCK; i++)
        calculated += i >= 148 && i < 156 ? ' ' : header[i];
    if (calculated != checksum || *size > MAX_ENTRY_BYTES)
        return -1;
    *directory = header[156] == '5';
    if (header[156] != 0 && header[156] != '0' && !*directory)
        return -1;
    if (*directory && *size)
        return -1;
    return tar_path(header, *directory, relative, 100);
}

static int all_zero(const uint8_t *bytes, size_t count)
{
    for (size_t i = 0; i < count; i++)
        if (bytes[i])
            return 0;
    return 1;
}

static int verify_written(const char *path, uint32_t size, uint32_t expected)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return -1;
    uint8_t bytes[4096];
    uint32_t remaining = size, crc = 0xffffffffU;
    while (remaining) {
        size_t want = remaining < sizeof(bytes) ? remaining : sizeof(bytes);
        ssize_t got = read(fd, (char *)bytes, want);
        if (got <= 0) {
            close(fd);
            return -1;
        }
        crc = crc_add(crc, bytes, got);
        remaining -= got;
    }
    ssize_t extra = read(fd, (char *)bytes, 1);
    int closed = close(fd);
    return extra == 0 && !closed && (crc ^ 0xffffffffU) == expected ? 0 : -1;
}

static int tar_walk(archive_reader_t *reader, const char *release, int extract)
{
    uint8_t header[TAR_BLOCK], bytes[4096];
    uint32_t entries = 0, total = 0;
    int has_osh = 0, has_sh = 0, has_kernel = 0, has_root = 0;
    for (;;) {
        if (archive_exact(reader, header, sizeof(header)))
            return -1;
        if (all_zero(header, sizeof(header))) {
            if (archive_exact(reader, header, sizeof(header)) ||
                !all_zero(header, sizeof(header)) || !has_root || !has_osh || !has_sh ||
                !has_kernel)
                return -1;
            int n;
            while ((n = archive_read(reader, bytes, sizeof(bytes))) > 0)
                if (!all_zero(bytes, n))
                    return -1;
            return n == 0 ? 0 : -1;
        }
        char relative[100];
        uint32_t size, mode;
        int directory;
        if (tar_entry(header, relative, &size, &mode, &directory) || ++entries > MAX_ENTRIES ||
            total > MAX_ARCHIVE_BYTES - size)
            return -1;
        total += size;
        if (!relative[0]) {
            if (!directory || has_root)
                return -1;
            has_root = 1;
        } else if (!has_root)
            return -1;
        int osh = !directory && strcmp(relative, "bin/osh") == 0;
        int sh = !directory && strcmp(relative, "bin/sh") == 0;
        int kernel = !directory && strcmp(relative, "kernel.elf") == 0;
        if ((osh || sh || kernel) && size < 4)
            return -1;
        char target[256];
        int out = -1;
        if (extract && relative[0]) {
            size_t base = strlen(release), name = strlen(relative);
            if (base + name + 2 > sizeof(target))
                return -1;
            memcpy(target, release, base);
            target[base] = '/';
            memcpy(target + base + 1, relative, name + 1);
            if (directory) {
                if (mkdir(target, mode & 0777))
                    return -1;
            } else {
                out = open(target, O_WRONLY | O_CREAT | O_EXCL, mode & 0777);
                if (out < 0)
                    return -1;
            }
        }
        uint32_t file_size = size, crc = 0xffffffffU;
        uint32_t padded = (size + TAR_BLOCK - 1) & ~(TAR_BLOCK - 1);
        while (padded) {
            size_t take = padded < sizeof(bytes) ? padded : sizeof(bytes);
            if (archive_exact(reader, bytes, take)) {
                if (out >= 0)
                    close(out);
                return -1;
            }
            size_t data = size < take ? size : take;
            if ((osh || sh || kernel) && size == file_size) {
                if (memcmp(bytes, "\177ELF", 4) != 0) {
                    if (out >= 0)
                        close(out);
                    return -1;
                }
                if (osh)
                    has_osh = 1;
                if (sh)
                    has_sh = 1;
                if (kernel)
                    has_kernel = 1;
            }
            if (data && out >= 0) {
                crc = crc_add(crc, bytes, data);
                const uint8_t *at = bytes;
                size_t left = data;
                while (left) {
                    ssize_t written = write(out, (const char *)at, left);
                    if (written <= 0) {
                        close(out);
                        return -1;
                    }
                    at += written;
                    left -= written;
                }
            }
            size -= data;
            padded -= take;
        }
        if (out >= 0) {
            if (close(out) || verify_written(target, file_size, crc ^ 0xffffffffU))
                return -1;
        }
    }
}

int archive_process(const char *source, const char *release, int extract)
{
    crc_init();
    archive_reader_t *reader = malloc(sizeof(*reader));
    if (!reader)
        return -1;
    int result = archive_open(reader, source);
    if (!result)
        result = tar_walk(reader, release, extract);
    if (reader->inflater)
        free(reader->inflater);
    if (reader->fd >= 0)
        close(reader->fd);
    free(reader);
    return result;
}
