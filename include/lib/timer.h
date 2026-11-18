#ifndef OS_TIMER_H
#define OS_TIMER_H

#include "lib/my_list.h"
#include <stdint.h>
#include "task.h"
#include "lib/atomic.h"
#include "const.h"

enum timer_type_enum{
    TIMER_TASK_SING,
    TIMER_TASK_PERIODIC,
    TIMER_SYS_SING,
    TIMER_SYS_PERIODIC
};

typedef struct timer
{
    /* 时钟的下一次的ticks */
    uint64_t ticks;
    /* 周期性时钟的间隔 */
    uint32_t delta_ticks;
    enum timer_type_enum timer_type;
    list_head_t list_item;
    list_head_t in_task_item;
    pcb_t *task;
    uint32_t signal;
} timer_t;

// local_timer_timeout的返回取值约定：位标志
void mdelay(uint64_t ms);
int sys_sleep_ms(uint32_t milliseconds);
void hpet_udelay(uint64_t us);
uint64_t hpet_counter_now(void);
uint64_t hpet_elapsed_ticks(uint64_t start, uint64_t end);
uint64_t hpet_counter_frequency_hz(void);
uint64_t hpet_elapsed_ms(uint64_t start, uint64_t end);

extern atomic_64_t wall_clock_ticks;
extern atomic_64_t wall_clock_adjustment_ticks;
static inline uint64_t wall_time_ticks(void){
    return atomic_64_read(&wall_clock_ticks) +
           atomic_64_read(&wall_clock_adjustment_ticks);
}
static inline uint64_t get_time(void){
    return wall_time_ticks() / CLOCK_FREQ;
}

#endif
