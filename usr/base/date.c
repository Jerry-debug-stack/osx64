#include "sysapi.h"
#include "uprintf.h"

static int leap(unsigned year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static void two(char *out, unsigned value)
{
    out[0] = '0' + value / 10;
    out[1] = '0' + value % 10;
}

int main(char *argv[])
{
    if (argv && argv[0]) {
        dprintf(2, "usage: date\n");
        return 2;
    }
    utimespec_t now;
    if (clock_gettime(&now) || now.tv_sec > 253402300799ULL) {
        dprintf(2, "date: clock unavailable\n");
        return 1;
    }
    uint64_t days = now.tv_sec / 86400;
    uint64_t seconds = now.tv_sec % 86400;
    unsigned year = 1970;
    while (days >= (uint64_t)(leap(year) ? 366 : 365))
        days -= leap(year++) ? 366 : 365;
    static const unsigned month_days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    unsigned month = 1;
    while (month <= 12) {
        unsigned length = month_days[month - 1] +
                          (month == 2 && leap(year));
        if (days < length) break;
        days -= length;
        month++;
    }
    char display[] = "0000-00-00 00:00:00 UTC";
    display[0] = '0' + (year / 1000) % 10;
    display[1] = '0' + (year / 100) % 10;
    two(display + 2, year % 100);
    two(display + 5, month);
    two(display + 8, (unsigned)days + 1);
    two(display + 11, seconds / 3600);
    two(display + 14, seconds / 60 % 60);
    two(display + 17, seconds % 60);
    printf("%s (epoch %lu)\n", display, now.tv_sec);
    return 0;
}
