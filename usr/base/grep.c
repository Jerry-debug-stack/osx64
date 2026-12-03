#include "textutil.h"
#include "uprintf.h"
#include "ustring.h"

static int contains(const char *line, size_t length, const char *pattern, size_t pattern_length)
{
    if (pattern_length > length)
        return 0;
    for (size_t i = 0; i <= length - pattern_length; i++)
        if (memcmp(line + i, pattern, pattern_length) == 0)
            return 1;
    return 0;
}

int main(char *argv[])
{
    int numbered = argv && argv[0] && strcmp(argv[0], "-n") == 0;
    int arg = numbered ? 1 : 0;
    if (!argv || !argv[arg] || (argv[arg + 1] && argv[arg + 2])) {
        dprintf(2, "usage: grep [-n] pattern [file] (literal pattern)\n");
        exit(2);
    }
    const char *pattern = argv[arg];
    const char *path = argv[arg + 1];
    size_t pattern_length = strlen(pattern);
    int fd = text_open_input(path);
    if (fd < 0) {
        dprintf(2, "grep: cannot open %s\n", path);
        exit(2);
    }
    text_line_reader_t reader = {.fd = fd};
    size_t line_number = 0;
    int found = 0, failed = 0;
    for (;;) {
        int next = text_line_next(&reader);
        if (!next)
            break;
        if (next < 0) {
            failed = 1;
            break;
        }
        line_number++;
        if (!contains(reader.line, reader.length, pattern, pattern_length))
            continue;
        found = 1;
        if ((numbered && printf("%lu:", (uint64_t)line_number) < 0) ||
            text_write(reader.line, reader.length) != 0) {
            failed = 1;
            break;
        }
    }
    text_line_free(&reader);
    if (fd != 0)
        close(fd);
    if (failed)
        dprintf(2, "grep: input, output, or line limit failed\n");
    exit(failed ? 2 : found ? 0 : 1);
}
