#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "psa/crypto.h"
#include "mbedtls/platform_util.h"

extern int getrandom(void *buffer, size_t length);
typedef struct os_time_snapshot {
    uint64_t tv_sec;
    uint64_t tv_nsec;
} os_time_snapshot_t;
extern int clock_getmonotonic(os_time_snapshot_t *snapshot);

void mbedtls_platform_zeroize(void *buffer, size_t length)
{
    volatile unsigned char *bytes = buffer;
    while (length--)
        *bytes++ = 0;
}

mbedtls_ms_time_t mbedtls_ms_time(void)
{
    os_time_snapshot_t now;
    if (clock_getmonotonic(&now))
        return 0;
    return now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int random_fill(uint8_t *output, size_t length)
{
    while (length) {
        size_t chunk = length > 256 ? 256 : length;
        int got = getrandom(output, chunk);
        if (got <= 0)
            return -1;
        output += got;
        length -= got;
    }
    return 0;
}

int tls_random(void *context, unsigned char *output, size_t length)
{
    (void)context;
    return random_fill(output, length) ? -1 : 0;
}

psa_status_t mbedtls_psa_external_get_random(mbedtls_psa_external_random_context_t *context,
                                             uint8_t *output, size_t length, size_t *output_length)
{
    (void)context;
    *output_length = 0;
    if (random_fill(output, length))
        return PSA_ERROR_HARDWARE_FAILURE;
    *output_length = length;
    return PSA_SUCCESS;
}

static int leap(unsigned year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

struct tm *mbedtls_platform_gmtime_r(const mbedtls_time_t *input, struct tm *output)
{
    static const unsigned days_in_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (!input || !output || *input < 0)
        return NULL;
    uint64_t seconds = (uint64_t)*input;
    uint64_t days = seconds / 86400;
    if (days > 60000)
        return NULL;
    unsigned year = 1970;
    while (days >= (unsigned)(leap(year) ? 366 : 365))
        days -= leap(year++) ? 366 : 365;
    unsigned yday = (unsigned)days;
    unsigned month = 0;
    while (month < 12) {
        unsigned month_days = days_in_month[month] + (month == 1 && leap(year));
        if (days < month_days)
            break;
        days -= month_days;
        month++;
    }
    if (month == 12)
        return NULL;
    output->tm_year = year - 1900;
    output->tm_mon = month;
    output->tm_mday = (int)days + 1;
    output->tm_yday = yday;
    output->tm_wday = (int)((seconds / 86400 + 4) % 7);
    output->tm_hour = seconds / 3600 % 24;
    output->tm_min = seconds / 60 % 60;
    output->tm_sec = seconds % 60;
    output->tm_isdst = 0;
    return output;
}
