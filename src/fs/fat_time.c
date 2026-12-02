#include "fs/fat_time.h"
#include "uerror.h"

static int fat_leap(int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

static unsigned fat_month_days(int year, unsigned month)
{
    static const uint8_t days[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    return days[month - 1] + (month == 2 && fat_leap(year));
}

int fat_time_encode(int64_t seconds, uint16_t *date, uint16_t *time)
{
    if (!date || !time || seconds < 0) return OS_ERR_TOO_LARGE;
    uint64_t days = (uint64_t)seconds / 86400;
    uint32_t within = (uint64_t)seconds % 86400;
    int year = 1970;
    while (year <= 2107 && days >= 365U + fat_leap(year))
        days -= 365U + fat_leap(year++);
    if (year < 1980 || year > 2107) return OS_ERR_TOO_LARGE;
    unsigned month = 1;
    while (month <= 12 && days >= fat_month_days(year, month))
        days -= fat_month_days(year, month++);
    if (month > 12) return OS_ERR_TOO_LARGE;
    *date = (uint16_t)(((year - 1980) << 9) | (month << 5) | (days + 1));
    *time = (uint16_t)(((within / 3600) << 11) |
                       (((within / 60) % 60) << 5) |
                       ((within % 60) / 2));
    return 0;
}

int64_t fat_time_decode(uint16_t date, uint16_t time)
{
    int year = 1980 + (date >> 9);
    unsigned month = (date >> 5) & 15;
    unsigned day = date & 31;
    unsigned hour = time >> 11;
    unsigned minute = (time >> 5) & 63;
    unsigned second = (time & 31) * 2;
    if (!date || month < 1 || month > 12 || day < 1 ||
        day > fat_month_days(year, month) || hour > 23 || minute > 59 ||
        second > 59) return 0;
    uint64_t days = 0;
    for (int y = 1970; y < year; y++) days += 365U + fat_leap(y);
    for (unsigned m = 1; m < month; m++) days += fat_month_days(year, m);
    days += day - 1;
    return (int64_t)(days * 86400 + hour * 3600 + minute * 60 + second);
}
