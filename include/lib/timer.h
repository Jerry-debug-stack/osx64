#ifndef OS_TIMER_H
#define OS_TIMER_H

#include "lib/my_list.h"
#include <stdint.h>
#include "task.h"
#include "lib/atomic.h"
#include "const.h"
#include "lib/timer_types.h"

// local_timer_timeout的返回取值约定：位标志
void mdelay(uint64_t ms);
int sys_sleep_ms(uint32_t milliseconds);
int sys_sleep_ns(uint64_t nanoseconds);
int timer_arm_task(uint64_t nanoseconds, uint32_t signal);
int sys_timer_lazy_test(uint64_t nanoseconds);
void hpet_udelay(uint64_t us);
uint64_t hpet_counter_now(void);
uint64_t hpet_elapsed_ticks(uint64_t start, uint64_t end);
uint64_t hpet_counter_frequency_hz(void);
uint64_t hpet_elapsed_ms(uint64_t start, uint64_t end);

extern atomic_64_t wall_clock_offset_ns;

uint64_t hpet_time_ns(void);
uint64_t wall_time_ns(void);

static inline uint64_t get_time(void)
{
    return wall_time_ns() / 1000000000ULL;
}

#endif
