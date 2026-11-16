#include "const.h"
#include "lib/irq_event.h"
#include "lib/io.h"
#include "task.h"

#define IRQ_EVENT_MAX 4

static irq_event_t *events[IRQ_EVENT_MAX];
static uint32_t event_count;

int irq_event_init(irq_event_t *event, uint32_t watchdog_ms)
{
    if (!event || !watchdog_ms || event_count >= IRQ_EVENT_MAX)
        return -1;
    init_wait_queue(&event->wait);
    event->sequence = 0;
    event->pending_irq = 0;
    event->watchdog_ticks =
        ((uint64_t)watchdog_ms * CLOCK_FREQ + 999) / 1000;
    event->last_wake_ticks = 0;
    events[event_count] = event;
    __atomic_store_n(&event_count, event_count + 1, __ATOMIC_RELEASE);
    return 0;
}

uint64_t irq_event_sequence(irq_event_t *event)
{
    return __atomic_load_n(&event->sequence, __ATOMIC_ACQUIRE);
}

void irq_event_signal_irq(irq_event_t *event)
{
    __atomic_add_fetch(&event->sequence, 1, __ATOMIC_RELEASE);
    if (__atomic_load_n(&get_current()->preempt_count,
                        __ATOMIC_RELAXED) == 0)
        wake_up_all_io(&event->wait);
    else
        __atomic_store_n(&event->pending_irq, 1, __ATOMIC_RELEASE);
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

void irq_event_dispatch(uint64_t ticks)
{
    uint32_t count = __atomic_load_n(&event_count, __ATOMIC_ACQUIRE);
    for (uint32_t i = 0; i < count; i++) {
        irq_event_t *event = events[i];
        int pending = __atomic_exchange_n(&event->pending_irq, 0,
                                          __ATOMIC_ACQ_REL);
        if (!pending && ticks - event->last_wake_ticks < event->watchdog_ticks)
            continue;
        if (!pending)
            __atomic_add_fetch(&event->sequence, 1, __ATOMIC_RELEASE);
        event->last_wake_ticks = ticks;
        if (pending)
            wake_up_all_io(&event->wait);
        else
            wake_up_all(&event->wait);
    }
}
