#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"
#include "mem.h"
#include "../osctl/vendor/miniz/miniz_tdef.h"
#include "../osctl/vendor/miniz/miniz_tinfl.h"
#include "../osctl/vendor/miniz/miniz.h"

#define INPUT_BYTES 4096U

typedef struct gzip_input {
    int fd;
    uint8_t bytes[INPUT_BYTES];
    size_t at, end;
} gzip_input_t;

typedef struct gzip_output {
    int fd;
    int failed;
} gzip_output_t;

static int write_all(int fd, const void *data, size_t count)
{
    const char *bytes = data;
    while (count) {
        ssize_t size = write(fd, bytes, count);
        if (size <= 0)
            return -1;
        bytes += size;
        count -= (size_t)size;
    }
    return 0;
}

static int refill(gzip_input_t *input)
{
    if (input->at < input->end)
        return 1;
    ssize_t size = read(input->fd, (char *)input->bytes, sizeof(input->bytes));
    if (size <= 0)
        return size == 0 ? 0 : -1;
    input->at = 0;
    input->end = (size_t)size;
    return 1;
}

static int next_byte(gzip_input_t *input, uint8_t *byte)
{
    if (refill(input) != 1)
        return -1;
    *byte = input->bytes[input->at++];
    return 0;
}

static int header_byte(gzip_input_t *input, uint8_t *byte, mz_ulong *crc)
{
    if (next_byte(input, byte))
        return -1;
    *crc = mz_crc32(*crc, byte, 1);
    return 0;
}

static int read_header(gzip_input_t *input)
{
    uint8_t header[10];
    mz_ulong crc = MZ_CRC32_INIT;
    for (unsigned i = 0; i < sizeof(header); i++)
        if (header_byte(input, &header[i], &crc))
            return -1;
    if (header[0] != 0x1f || header[1] != 0x8b || header[2] != 8 || (header[3] & 0xe0))
        return -1;
    unsigned flags = header[3];
    if (flags & 4) {
        uint8_t lo, hi, byte;
        if (header_byte(input, &lo, &crc) || header_byte(input, &hi, &crc))
            return -1;
        unsigned extra = lo | (unsigned)hi << 8;
        while (extra--)
            if (header_byte(input, &byte, &crc))
                return -1;
    }
    for (unsigned bit = 3; bit <= 4; bit++) {
        if (!(flags & (1U << bit)))
            continue;
        unsigned count = 0;
        uint8_t byte;
        do {
            if (++count > 4096 || header_byte(input, &byte, &crc))
                return -1;
        } while (byte);
    }
    if (flags & 2) {
        uint8_t lo, hi;
        if (next_byte(input, &lo) || next_byte(input, &hi) ||
            (crc & 0xffff) != (lo | (unsigned)hi << 8))
            return -1;
    }
    return 0;
}

static int read_trailer(gzip_input_t *input, uint32_t crc, uint32_t total)
{
    uint8_t trailer[8];
    for (unsigned i = 0; i < sizeof(trailer); i++)
        if (next_byte(input, &trailer[i]))
            return -1;
    uint32_t expected_crc = (uint32_t)trailer[0] | (uint32_t)trailer[1] << 8 |
                            (uint32_t)trailer[2] << 16 | (uint32_t)trailer[3] << 24;
    uint32_t expected_size = (uint32_t)trailer[4] | (uint32_t)trailer[5] << 8 |
                             (uint32_t)trailer[6] << 16 | (uint32_t)trailer[7] << 24;
    return expected_crc == crc && expected_size == total && refill(input) == 0 ? 0 : -1;
}

static int decompress_file(int source, int target)
{
    gzip_input_t *input = malloc(sizeof(*input));
    tinfl_decompressor *inflater = malloc(sizeof(*inflater));
    uint8_t *window = malloc(TINFL_LZ_DICT_SIZE);
    if (!input || !inflater || !window) {
        free(window);
        free(inflater);
        free(input);
        return -1;
    }
    input->fd = source;
    input->at = input->end = 0;
    int failed = read_header(input);
    if (!failed)
        tinfl_init(inflater);
    size_t at = 0;
    uint32_t crc = MZ_CRC32_INIT, total = 0;
    while (!failed) {
        if (at == TINFL_LZ_DICT_SIZE)
            at = 0;
        if (refill(input) != 1) {
            failed = 1;
            break;
        }
        size_t available = input->end - input->at;
        size_t produced = TINFL_LZ_DICT_SIZE - at;
        tinfl_status status =
            tinfl_decompress(inflater, input->bytes + input->at, &available, window, window + at,
                             &produced, TINFL_FLAG_HAS_MORE_INPUT);
        input->at += available;
        if (target >= 0 && write_all(target, window + at, produced)) {
            failed = 1;
            break;
        }
        crc = mz_crc32(crc, window + at, produced);
        total += (uint32_t)produced;
        at += produced;
        if (status == TINFL_STATUS_DONE) {
            failed = read_trailer(input, crc, total);
            break;
        }
        if (status != TINFL_STATUS_HAS_MORE_OUTPUT && status != TINFL_STATUS_NEEDS_MORE_INPUT) {
            failed = 1;
            break;
        }
        if (!available && !produced) {
            failed = 1;
            break;
        }
    }
    free(window);
    free(inflater);
    free(input);
    return failed ? -1 : 0;
}

static mz_bool put_compressed(const void *data, int count, void *context)
{
    gzip_output_t *output = context;
    if (count < 0 || write_all(output->fd, data, (size_t)count)) {
        output->failed = 1;
        return MZ_FALSE;
    }
    return MZ_TRUE;
}

static int compress_file(int source, int target, int fast)
{
    static const uint8_t header[10] = {0x1f, 0x8b, 8, 0, 0, 0, 0, 0, 0, 3};
    tdefl_compressor *compressor = malloc(sizeof(*compressor));
    uint8_t *input = malloc(16384);
    if (!compressor || !input) {
        free(input);
        free(compressor);
        return -1;
    }
    gzip_output_t output = {.fd = target, .failed = 0};
    int flags = fast ? 1 | TDEFL_GREEDY_PARSING_FLAG : TDEFL_DEFAULT_MAX_PROBES;
    int failed = write_all(target, header, sizeof(header)) ||
                 tdefl_init(compressor, put_compressed, &output, flags) != TDEFL_STATUS_OKAY;
    uint32_t total = 0;
    mz_ulong crc = MZ_CRC32_INIT;
    while (!failed) {
        ssize_t size = read(source, (char *)input, 16384);
        if (size < 0) {
            failed = 1;
            break;
        }
        if (!size)
            break;
        crc = mz_crc32(crc, input, (size_t)size);
        total += (uint32_t)size;
        if (tdefl_compress_buffer(compressor, input, (size_t)size, TDEFL_NO_FLUSH) !=
            TDEFL_STATUS_OKAY)
            failed = 1;
    }
    if (!failed && tdefl_compress_buffer(compressor, NULL, 0, TDEFL_FINISH) != TDEFL_STATUS_DONE)
        failed = 1;
    uint8_t trailer[8];
    for (unsigned i = 0; i < 4; i++) {
        trailer[i] = (uint8_t)(crc >> (i * 8));
        trailer[4 + i] = (uint8_t)(total >> (i * 8));
    }
    if (!failed && write_all(target, trailer, sizeof(trailer)))
        failed = 1;
    free(input);
    free(compressor);
    return failed || output.failed ? -1 : 0;
}

int main(char *argv[])
{
    int decompress = 0, test = 0, fast = 0;
    char *source, *output = NULL;
    /* sbase tar invokes gzip -cdf with a pipe on standard input.  Keep this
       path byte-transparent: a success message would corrupt the tar stream. */
    if (argv[0] && (!strcmp(argv[0], "-cdf") || !strcmp(argv[0], "-cd"))) {
        if (argv[1] && argv[2]) {
            dprintf(2, "usage: gzip -cdf [INPUT]\n");
            return 2;
        }
        int from = 0;
        if (argv[1] && strcmp(argv[1], "-")) {
            from = open(argv[1], O_RDONLY | O_NOFOLLOW, 0);
            if (from < 0) {
                dprintf(2, "gzip: cannot read input file\n");
                return 1;
            }
        }
        int result = decompress_file(from, 1);
        if (from != 0 && close(from))
            result = -1;
        if (result)
            dprintf(2, "gzip: invalid input or I/O error\n");
        return result ? 1 : 0;
    }
    if (argv[0] && (!strcmp(argv[0], "-d") || !strcmp(argv[0], "-t") || !strcmp(argv[0], "-1") ||
                    !strcmp(argv[0], "-6"))) {
        decompress = !strcmp(argv[0], "-d");
        test = !strcmp(argv[0], "-t");
        fast = !strcmp(argv[0], "-1");
        argv++;
    }
    source = argv[0];
    if (source)
        output = argv[1];
    if (!source || (test ? output != NULL : !output || argv[2] != NULL) ||
        (!test && !strcmp(source, output))) {
        dprintf(2, "usage: gzip [-1|-6|-d] INPUT OUTPUT | gzip -t INPUT\n");
        return 2;
    }
    int from = open(source, O_RDONLY | O_NOFOLLOW, 0);
    stat_t stat;
    if (from < 0 || fstat(from, &stat) || !S_ISREG(stat.mode)) {
        if (from >= 0)
            close(from);
        dprintf(2, "gzip: cannot read regular input file\n");
        return 1;
    }
    int to = -1;
    if (!test) {
        to = open(output, O_WRONLY | O_CREAT | O_EXCL, 0644);
        if (to < 0) {
            close(from);
            dprintf(2, "gzip: output already exists or cannot be created\n");
            return 1;
        }
    }
    int result = decompress || test ? decompress_file(from, to) : compress_file(from, to, fast);
    if (close(from))
        result = -1;
    if (to >= 0 && close(to))
        result = -1;
    if (result && to >= 0)
        unlink(output);
    if (result)
        dprintf(2, "gzip: invalid input or I/O error\n");
    else if (test)
        printf("gzip: verified %s\n", source);
    else
        printf("gzip: wrote %s\n", output);
    return result ? 1 : 0;
}
