#ifndef OS_MACHINE_UART_H
#define OS_MACHINE_UART_H

#include <stddef.h>

void uart_init(void);
void uart_write(const char *buf, size_t len);
size_t uart_read(char *buf, size_t len);

#endif
