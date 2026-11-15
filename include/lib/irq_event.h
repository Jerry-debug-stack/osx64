#ifndef OS_IRQ_EVENT_H
#define OS_IRQ_EVENT_H

#include <stdint.h>
#include "lib/wait_queue.h"

/* Hard IRQ handlers can wake directly when the interrupted task holds no
 * spinlock. Otherwise the BSP timer performs the wake after its existing
 * preempt-count check, avoiding same-CPU lock re-entry. */
typedef struct irq_event {
    wait_queue_t wait;
    uint64_t sequence;
    uint32_t pending_irq;
    uint32_t watchdog_ticks;
    uint64_t last_wake_ticks;
} irq_event_t;

int irq_event_init(irq_event_t *event, uint32_t watchdog_ms);
uint64_t irq_event_sequence(irq_event_t *event);
void irq_event_signal_irq(irq_event_t *event);
void irq_event_signal(irq_event_t *event);
void irq_event_wait(irq_event_t *event, uint64_t *seen);
void irq_event_dispatch(uint64_t ticks);

#endif
