#ifndef OS_MACHINE_UART_H
#define OS_MACHINE_UART_H

#include <stddef.h>
#include <stdbool.h>

void uart_init(void);
/* Called after the I/O APIC and the console wait queue are initialized. */
bool uart_start_rx_irq(void (*notify)(void));
bool uart_rx_irq_enabled(void);
void uart_write(const char *buf, size_t len);
/* PTY output has already passed the line discipline (including ONLCR). */
void uart_write_raw(const char *buf, size_t len);
/* Fatal exception path only: bypasses the ordinary output lock. */
void uart_write_emergency(const char *buf, size_t len);
/* On an overrun, discards the incomplete burst and reports it to the caller. */
size_t uart_read(char *buf, size_t len, bool *overrun);

#endif
