#include "sysapi.h"
#include "uconst.h"
#include "uprintf.h"
#include "ustring.h"

static int parse_integer(const char *text, int64_t *result)
{
    if (!text || !*text)
        return -1;
    int negative = *text == '-';
    if (negative || *text == '+')
        text++;
    if (!*text)
        return -1;
    uint64_t limit = negative ? (uint64_t)INT64_MAX + 1 : INT64_MAX;
    uint64_t value = 0;
    for (; *text; text++) {
        if (*text < '0' || *text > '9')
            return -1;
        uint64_t digit = (uint64_t)(*text - '0');
        if (value > (limit - digit) / 10)
            return -1;
        value = value * 10 + digit;
    }
    *result = negative ? (value == (uint64_t)INT64_MAX + 1 ? INT64_MIN : -(int64_t)value)
                       : (int64_t)value;
    return 0;
}

static int check_file(const char *kind, const char *path)
{
    int fd = open(path, O_RDONLY, 0);
    if (fd < 0)
        return 1;
    stat_t stat;
    int result = fstat(fd, &stat);
    close(fd);
    if (result != 0)
        return 2;
    if (strcmp(kind, "-e") == 0)
        return 0;
    if (strcmp(kind, "-f") == 0)
        return S_ISREG(stat.mode) ? 0 : 1;
    return S_ISDIR(stat.mode) ? 0 : 1;
}

int main(char *argv[])
{
    int count = 0;
    while (argv && argv[count])
        count++;
    if (count == 2 &&
        (strcmp(argv[0], "-e") == 0 || strcmp(argv[0], "-f") == 0 || strcmp(argv[0], "-d") == 0))
        exit(check_file(argv[0], argv[1]));
    if (count == 3) {
        int comparison = strcmp(argv[0], argv[2]);
        if (strcmp(argv[1], "=") == 0)
            exit(comparison == 0 ? 0 : 1);
        if (strcmp(argv[1], "!=") == 0)
            exit(comparison != 0 ? 0 : 1);
        int64_t left, right;
        if (parse_integer(argv[0], &left) || parse_integer(argv[2], &right))
            exit(2);
        if (strcmp(argv[1], "-eq") == 0)
            exit(left == right ? 0 : 1);
        if (strcmp(argv[1], "-ne") == 0)
            exit(left != right ? 0 : 1);
        if (strcmp(argv[1], "-lt") == 0)
            exit(left < right ? 0 : 1);
        if (strcmp(argv[1], "-le") == 0)
            exit(left <= right ? 0 : 1);
        if (strcmp(argv[1], "-gt") == 0)
            exit(left > right ? 0 : 1);
        if (strcmp(argv[1], "-ge") == 0)
            exit(left >= right ? 0 : 1);
    }
    dprintf(2, "usage: test {-e|-f|-d} path | test left {=|!=|-eq|-ne|-lt|-le|-gt|-ge} right\n");
    exit(2);
}
