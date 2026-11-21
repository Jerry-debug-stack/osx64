#ifndef OS_IRQ_EVENT_H
#define OS_IRQ_EVENT_H

#include <stdint.h>
#include "lib/wait_queue.h"

/* Events are woken only by their producer.  Waiters compare sequence before
 * enqueueing, so an event arriving between that check and sleep is not lost. */
typedef struct irq_event {
    wait_queue_t wait;
    uint64_t sequence;
} irq_event_t;

int irq_event_init(irq_event_t *event);
uint64_t irq_event_sequence(irq_event_t *event);
void irq_event_signal_irq(irq_event_t *event);
void irq_event_signal(irq_event_t *event);
void irq_event_wait(irq_event_t *event, uint64_t *seen);
wait_result_t irq_event_wait_until(irq_event_t *event, uint64_t *seen,
                                   uint64_t deadline_ns);

#endif
