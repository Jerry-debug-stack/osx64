#include "sysapi.h"
#include "uprintf.h"

static int parse_length(const char *text, off_t *length)
{
    if (!text || !*text)
        return -1;
    uint64_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return -1;
        unsigned int digit = (unsigned int)(*text - '0');
        if (value > ((uint64_t)INT64_MAX - digit) / 10)
            return -1;
        value = value * 10 + digit;
    }
    *length = (off_t)value;
    return 0;
}

int main(char *argv[])
{
    if (!argv || !argv[0] || !argv[1] || argv[2]) {
        dprintf(2, "usage: truncate file length\n");
        exit(2);
    }
    off_t length;
    if (parse_length(argv[1], &length) != 0) {
        dprintf(2, "truncate: invalid length '%s'\n", argv[1]);
        exit(2);
    }
    if (truncate(argv[0], length) != 0) {
        dprintf(2, "truncate: cannot resize '%s'\n", argv[0]);
        exit(1);
    }
    exit(0);
}
