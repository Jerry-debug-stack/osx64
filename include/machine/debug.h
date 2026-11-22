#ifndef OS_DEBUG_H
#define OS_DEBUG_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Default CPU id for the optional diagnostic core.  The runtime id is
 * selected with debug.core=; the feature defaults to disabled. */
#define DEBUG_CPU_ID        4
#define DEBUG_POOL_SIZE     (256 * 1024)
#define DEBUG_LINE_SIZE     192
#define DEBUG_MAX_TASKS     256
#define DEBUG_MAX_TIMERS    128

extern uint32_t debug_cpu_id;
extern bool debug_core_enabled;

void debug_core_init(void);
void debug_core_main(void);

#endif
