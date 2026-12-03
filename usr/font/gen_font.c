/* Convert GNU Unifont's Plane 0 .hex stream into a compact, indexed bitmap. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define FONT_COUNT 65536u
#define DATA_CAPACITY (FONT_COUNT * 33u)

static int hex_digit(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}

int main(int argc, char **argv)
{
    if (argc != 2)
        return 2;
    uint32_t *offsets = calloc(FONT_COUNT, sizeof(*offsets));
    unsigned char *data = malloc(DATA_CAPACITY);
    if (!offsets || !data)
        return 1;
    uint32_t used = 0, glyphs = 0;
    char line[128];
    while (fgets(line, sizeof(line), stdin)) {
        char *colon = strchr(line, ':');
        if (!colon || colon - line != 4)
            return 1;
        unsigned int cp = 0;
        for (int i = 0; i < 4; i++) {
            int digit = hex_digit(line[i]);
            if (digit < 0)
                return 1;
            cp = cp * 16 + (unsigned)digit;
        }
        size_t digits = strcspn(colon + 1, "\r\n");
        if (digits != 32 && digits != 64)
            return 1;
        uint32_t bytes = (uint32_t)digits / 2;
        if (offsets[cp] || used + 1 + bytes > DATA_CAPACITY)
            return 1;
        offsets[cp] = used + 1;
        data[used++] = bytes == 16 ? 1 : 2;
        for (uint32_t i = 0; i < bytes; i++) {
            int hi = hex_digit(colon[1 + 2 * i]);
            int lo = hex_digit(colon[2 + 2 * i]);
            if (hi < 0 || lo < 0)
                return 1;
            data[used++] = (unsigned char)(hi * 16 + lo);
        }
        glyphs++;
    }
    if (ferror(stdin) || glyphs < 40000)
        return 1;
    FILE *out = fopen(argv[1], "wb");
    if (!out)
        return 1;
    const uint32_t header[] = {0x31424655u, FONT_COUNT, used, glyphs};
    int ok = fwrite(header, sizeof(header), 1, out) == 1 &&
             fwrite(offsets, sizeof(*offsets), FONT_COUNT, out) == FONT_COUNT &&
             fwrite(data, 1, used, out) == used && fclose(out) == 0;
    free(offsets);
    free(data);
    return ok ? 0 : 1;
}
