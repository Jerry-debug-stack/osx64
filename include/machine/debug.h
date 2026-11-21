#ifndef OS_DEBUG_H
#define OS_DEBUG_H

#include <stddef.h>
#include <stdint.h>

#define DEBUG_CPU_ID        4
#define DEBUG_POOL_SIZE     (256 * 1024)
#define DEBUG_LINE_SIZE     192
#define DEBUG_MAX_TASKS     256
#define DEBUG_MAX_TIMERS    128

void debug_core_init(void);
void debug_core_main(void);

#endif
