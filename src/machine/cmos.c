#include <stdint.h>
#include "lib/io.h"
#include "lib/atomic.h"
#include "lib/timer.h"
#include "lib/safelist.h"
#include "machine/cmos.h"
#include "machine/acpi.h"
#include "const.h"
#include "view/view.h"

static uint8_t cmos_read_register(uint8_t reg) {
    io_outbyte(0x70, 0x80 | reg);
    io_delay();
    return io_inbyte(0x71);
}

static void cmos_write_register(uint8_t reg, uint8_t value)
{
    io_outbyte(0x70, 0x80 | reg);
    io_delay();
    io_outbyte(0x71, value);
}

static uint8_t cmos_century_register(void)
{
    /* ACPI century lives in CMOS bank 0, outside the RTC register block. */
    const struct acpi_sdt_header *fadt = acpi_find_table("FACP", 109, 0);
    if (!fadt) return 0;
    uint8_t index = ((const uint8_t *)fadt)[108];
    return index >= 0x0e && index < 0x80 ? index : 0;
}

static inline int get_update_in_progress_flag(void) {
    return cmos_read_register(0x0A) & 0x80;   // 返回位7（UIP）
}

static uint8_t bcd_to_binary(uint8_t bcd) {
    return (bcd & 0x0F) + ((bcd >> 4) * 10);
}

static uint8_t binary_to_bcd(uint8_t value)
{
    return (uint8_t)(((value / 10) << 4) | (value % 10));
}

// 定义时间结构
typedef struct rtc_time {
    uint8_t second;
    uint8_t minute;
    uint8_t hour;
    uint8_t day;
    uint8_t month;
    uint16_t year;
    uint8_t weekday;
} rtc_time_t;

static spinlock_t cmos_lock;
/* Realtime = HPET monotonic time + this signed nanosecond offset. */
atomic_64_t wall_clock_offset_ns;

static void cmos_decode_rtc(rtc_time_t *time, uint8_t second, uint8_t minute,
                            uint8_t hour, uint8_t day, uint8_t month,
                            uint8_t year, uint8_t weekday, uint8_t registerB) {
    if (!(registerB & 0x04)) {
        second  = bcd_to_binary(second);
        minute  = bcd_to_binary(minute);
        day     = bcd_to_binary(day);
        month   = bcd_to_binary(month);
        year    = bcd_to_binary(year);
        weekday = bcd_to_binary(weekday);
        uint8_t pm = hour & 0x80;
        hour = bcd_to_binary(hour & 0x7f) | pm;
    }

    if (!(registerB & 0x02)) {
        uint8_t pm = hour & 0x80;
        hour &= 0x7f;
        if (hour == 12)
            hour = 0;
        if (pm)
            hour += 12;
    } else {
        hour &= 0x7f;
    }

    time->second  = second;
    time->minute  = minute;
    time->hour    = hour;
    time->day     = day;
    time->month   = month;
    time->year    = 2000U + year;
    time->weekday = weekday;
}

static int is_leap_year(uint16_t year);
static const uint8_t month_days[12];

static int cmos_wait_ready(void)
{
    /* A stuck UIP must not hold interrupts disabled indefinitely. */
    for (unsigned int i = 0; i < 10000; i++)
        if (!get_update_in_progress_flag()) return 0;
    return -1;
}

static int cmos_read_rtc(rtc_time_t *time) {
    uint8_t second, minute, hour, day, month, year, weekday;
    uint8_t last_second, last_minute, last_hour, last_day, last_month, last_year;
    uint8_t registerB;

    if (cmos_wait_ready()) return -1;
    second   = cmos_read_register(0x00);
    minute   = cmos_read_register(0x02);
    hour     = cmos_read_register(0x04);
    day      = cmos_read_register(0x07);
    month    = cmos_read_register(0x08);
    year     = cmos_read_register(0x09);
    weekday  = cmos_read_register(0x06);

    for (unsigned int attempt = 0; attempt < 8; attempt++) {
        last_second   = second;
        last_minute   = minute;
        last_hour     = hour;
        last_day      = day;
        last_month    = month;
        last_year     = year;

        if (cmos_wait_ready()) return -1;
        second   = cmos_read_register(0x00);
        minute   = cmos_read_register(0x02);
        hour     = cmos_read_register(0x04);
        day      = cmos_read_register(0x07);
        month    = cmos_read_register(0x08);
        year     = cmos_read_register(0x09);
        weekday  = cmos_read_register(0x06);
        if (last_second == second && last_minute == minute &&
            last_hour == hour && last_day == day &&
            last_month == month && last_year == year)
            break;
        if (attempt == 7) return -1;
    }
    registerB = cmos_read_register(0x0B);

    cmos_decode_rtc(time, second, minute, hour, day, month, year, weekday,
                    registerB);
    if (time->year < 2000 || time->year > 2099 ||
        time->month < 1 || time->month > 12 ||
        time->day < 1 || time->day > month_days[time->month - 1] +
                      (time->month == 2 && is_leap_year(time->year)) ||
        time->hour > 23 || time->minute > 59 || time->second > 59)
        return -1;
    return 0;
}

static int is_leap_year(uint16_t year) {
    return (year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
}

static const uint8_t month_days[12] = {
    31, 28, 31, 30, 31, 30,
    31, 31, 30, 31, 30, 31
};

static uint64_t rtc_time_to_timestamp(const rtc_time_t *tm) {
    uint64_t days = 0;
    uint16_t year;
    uint8_t month;
    for (year = 1970; year < tm->year; year++) {
        days += is_leap_year(year) ? 366 : 365;
    }
    for (month = 1; month < tm->month; month++) {
        days += month_days[month - 1];
        if (month == 2 && is_leap_year(tm->year)) {
            days += 1;
        }
    }
    days += tm->day - 1;
    uint64_t seconds = days * 86400ULL;
    seconds += tm->hour * 3600ULL;
    seconds += tm->minute * 60ULL;
    seconds += tm->second;

    return seconds;
}

static int rtc_timestamp_to_time(uint64_t seconds, rtc_time_t *tm)
{
    if (seconds < 946684800ULL || seconds >= 4102444800ULL)
        return -1; /* The unextended RTC year field is 00..99. */
    uint64_t days = seconds / 86400;
    uint32_t year = 1970;
    while (days >= (uint64_t)(is_leap_year(year) ? 366 : 365))
        days -= is_leap_year(year++) ? 366 : 365;
    uint8_t month = 1;
    while (month <= 12) {
        uint8_t length = month_days[month - 1] +
                         (month == 2 && is_leap_year(year));
        if (days < length) break;
        days -= length;
        month++;
    }
    uint32_t day_seconds = seconds % 86400;
    tm->year = year;
    tm->month = month;
    tm->day = days + 1;
    tm->hour = day_seconds / 3600;
    tm->minute = day_seconds / 60 % 60;
    tm->second = day_seconds % 60;
    return 0;
}

int cmos_write_epoch_seconds(uint64_t seconds)
{
    rtc_time_t tm;
    if (rtc_timestamp_to_time(seconds, &tm)) return -2;
    uint8_t century_index = cmos_century_register();
    uint8_t intr = io_cli();
    spin_lock_preempt(&cmos_lock);
    if (cmos_wait_ready()) goto fail;
    uint8_t control = cmos_read_register(0x0b);
    if (control & 0x80) goto fail;
    uint8_t sec = tm.second, min = tm.minute, hour = tm.hour;
    uint8_t day = tm.day, month = tm.month, year = tm.year % 100;
    uint8_t century = tm.year / 100;
    if (!(control & 0x02)) {
        bool afternoon = hour >= 12;
        hour %= 12;
        if (!hour) hour = 12;
        if (!(control & 0x04)) hour = binary_to_bcd(hour);
        if (afternoon) hour |= 0x80;
    } else if (!(control & 0x04)) {
        hour = binary_to_bcd(hour);
    }
    if (!(control & 0x04)) {
        sec = binary_to_bcd(sec);
        min = binary_to_bcd(min);
        day = binary_to_bcd(day);
        month = binary_to_bcd(month);
        year = binary_to_bcd(year);
        century = binary_to_bcd(century);
    }
    /* Freeze calendar updates while all fields are replaced. Preserve the
     * firmware's data format, interrupt bits, and weekday register. */
    cmos_write_register(0x0b, control | 0x80);
    cmos_write_register(0x09, year);
    cmos_write_register(0x08, month);
    cmos_write_register(0x07, day);
    cmos_write_register(0x04, hour);
    cmos_write_register(0x02, min);
    cmos_write_register(0x00, sec);
    if (century_index) cmos_write_register(century_index, century);
    cmos_write_register(0x0b, control);
    rtc_time_t observed;
    int result = cmos_read_rtc(&observed);
    spin_unlock_preempt(&cmos_lock);
    io_set_intr(intr);
    if (result) return -1;
    uint64_t actual = rtc_time_to_timestamp(&observed);
    return actual >= seconds && actual - seconds <= 2 ? 0 : -1;
fail:
    spin_unlock_preempt(&cmos_lock);
    io_set_intr(intr);
    return -1;
}

int cmos_read_epoch_seconds(uint64_t *seconds)
{
    if (!seconds) return -1;
    rtc_time_t snapshot;
    uint8_t intr = io_cli();
    spin_lock_preempt(&cmos_lock);
    int result = cmos_read_rtc(&snapshot);
    spin_unlock_preempt(&cmos_lock);
    io_set_intr(intr);
    if (!result) *seconds = rtc_time_to_timestamp(&snapshot);
    return result;
}

void real_time_init(void){
    /* Keep BSP timer ticks out until the RTC baseline is published. */
    uint8_t intr = io_cli();
    spin_lock_init(&cmos_lock);
    uint64_t seconds;
    if (cmos_read_epoch_seconds(&seconds)) {
        seconds = 946684800ULL; /* 2000-01-01 until network time sync. */
        wb_printf("[ WARN  ] CMOS time unavailable; using 2000-01-01 UTC\n");
    }
    uint64_t epoch_ns = seconds * 1000000000ULL;
    uint64_t mono_ns = hpet_time_ns();
    atomic_64_set(&wall_clock_offset_ns,
                  (uint64_t)((int64_t)(epoch_ns - mono_ns)));
    io_set_intr(intr);
}
