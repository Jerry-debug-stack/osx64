#include "machine/uart.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include <stdbool.h>

#define COM1 0x3f8
#define UART_LSR_TX_EMPTY 0x20
#define UART_LSR_RX_READY 0x01
#define UART_POLL_LIMIT 100000

static bool uart_ready;
static spinlock_t uart_tx_lock;

void uart_init(void)
{
    uart_ready = false;
    spin_lock_init(&uart_tx_lock);
    io_outbyte(COM1 + 1, 0x00); // Disable UART interrupts.
    io_outbyte(COM1 + 3, 0x80); // Access the baud rate divisor.
    io_outbyte(COM1 + 0, 0x01); // 115200 baud.
    io_outbyte(COM1 + 1, 0x00);
    io_outbyte(COM1 + 3, 0x03); // 8 data bits, no parity, one stop bit.
    io_outbyte(COM1 + 2, 0x07); // Enable and clear the FIFOs.
    io_outbyte(COM1 + 4, 0x03); // DTR and RTS.
    uart_ready = true;
}

static void uart_putc(char ch)
{
    for (unsigned int i = 0; i < UART_POLL_LIMIT; i++) {
        if (io_inbyte(COM1 + 5) & UART_LSR_TX_EMPTY) {
            io_outbyte(COM1, (uint8_t)ch);
            return;
        }
    }
}

static void uart_write_unlocked(const char *buf, size_t len)
{
    if (!uart_ready || !buf)
        return;

    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n')
            uart_putc('\r');
        uart_putc(buf[i]);
    }
}

void uart_write(const char *buf, size_t len)
{
    if (!uart_ready || !buf)
        return;
    spin_lock(&uart_tx_lock);
    uart_write_unlocked(buf, len);
    spin_unlock(&uart_tx_lock);
}

void uart_write_emergency(const char *buf, size_t len)
{
    /* A fatal exception may have interrupted a task holding uart_tx_lock. */
    uart_write_unlocked(buf, len);
}

size_t uart_read(char *buf, size_t len)
{
    if (!uart_ready || !buf)
        return 0;

    size_t count = 0;
    while (count < len && (io_inbyte(COM1 + 5) & UART_LSR_RX_READY)) {
        char ch = (char)io_inbyte(COM1);
        buf[count++] = (ch == '\r') ? '\n' : ch;
    }
    return count;
}
