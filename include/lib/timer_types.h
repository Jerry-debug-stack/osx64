#ifndef OS_TIMER_TYPES_H
#define OS_TIMER_TYPES_H
#include <stdint.h>
#include "lib/my_list.h"
enum timer_type_enum {
    TIMER_TASK_SCHED,
    TIMER_TASK_SING,
    TIMER_TASK_PERIODIC,
    TIMER_SYS_SING,
    TIMER_SYS_PERIODIC,
    TIMER_SLEEP,
    TIMER_WAIT,
    TIMER_MAINTENANCE,
    TIMER_POSIX
};
typedef struct timer {
    uint64_t deadline_ns;
    uint64_t period_ns;
    enum timer_type_enum timer_type;
    list_head_t list_item;
    list_head_t in_task_item;
    struct pcb *task;
    uint32_t signal;
    uint32_t owner_cpu;
} timer_t;
#endif
