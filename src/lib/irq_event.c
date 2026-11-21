#include "const.h"
#include "lib/irq_event.h"
#include "lib/io.h"
#include "task.h"
#include "lib/timer.h"

int irq_event_init(irq_event_t *event)
{
    if (!event)
        return -1;
    init_wait_queue(&event->wait);
    event->sequence = 0;
    return 0;
}

uint64_t irq_event_sequence(irq_event_t *event)
{
    return __atomic_load_n(&event->sequence, __ATOMIC_ACQUIRE);
}

void irq_event_signal_irq(irq_event_t *event)
{
    __atomic_add_fetch(&event->sequence, 1, __ATOMIC_RELEASE);
    wake_up_all_io(&event->wait);
}

void irq_event_signal(irq_event_t *event)
{
    uint8_t intr = io_cli();
    __atomic_add_fetch(&event->sequence, 1, __ATOMIC_RELEASE);
    wake_up_all(&event->wait);
    io_set_intr(intr);
}

void irq_event_wait(irq_event_t *event, uint64_t *seen)
{
    uint8_t intr = io_cli();
    spin_lock(&event->wait.lock);
    uint64_t sequence = irq_event_sequence(event);
    if (sequence == *seen)
        sleep_on_locked(&event->wait);
    else
        spin_unlock(&event->wait.lock);
    *seen = irq_event_sequence(event);
    io_set_intr(intr);
}


wait_result_t irq_event_wait_until(irq_event_t *event, uint64_t *seen,
                                   uint64_t deadline_ns)
{
    uint8_t intr = io_cli();
    spin_lock(&event->wait.lock);
    uint64_t before = irq_event_sequence(event);
    wait_result_t result = WAIT_EVENT;
    if (before == *seen) {
        if (deadline_ns != UINT64_MAX && hpet_time_ns() >= deadline_ns)
            result = WAIT_TIMEOUT;
        else if (deadline_ns == UINT64_MAX) {
            if (sleep_on_interruptible_locked(&event->wait))
                result = WAIT_INTERRUPTED;
        }
        else
            result = wait_on_timeout_locked(&event->wait, deadline_ns, true);
    } else {
        spin_unlock(&event->wait.lock);
    }
    uint64_t after = irq_event_sequence(event);
    /* A real event wins over a simultaneous timeout. */
    if (after != before)
        result = WAIT_EVENT;
    *seen = after;
    io_set_intr(intr);
    return result;
}
