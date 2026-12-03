#include "machine/uart.h"
#include "machine/apic.h"
#include "lib/io.h"
#include "lib/safelist.h"
#include <stdbool.h>

#define COM1 0x3f8
#define UART_IER_RX 0x01
#define UART_IER_LINE 0x04
#define UART_IIR_NONE 0x01
#define UART_LSR_TX_EMPTY 0x20
#define UART_LSR_RX_READY 0x01
#define UART_LSR_RX_ERROR 0x1e
#define UART_POLL_LIMIT 100000
#define UART_RX_CAPACITY 16384

static bool uart_ready;
static bool uart_rx_irq_ready;
static spinlock_t uart_tx_lock;
static spinlock_t uart_rx_lock;
static char uart_rx_buf[UART_RX_CAPACITY];
static unsigned int uart_rx_head, uart_rx_tail;
static bool uart_rx_overrun;
static void (*uart_rx_notify)(void);
extern bool multi_core_start;

/* UART IRQ is the producer; the display server is the consumer.  Both take
 * the IRQ-safe lock because the consumer may run on the IRQ's CPU. */
static bool uart_drain_rx_locked(void)
{
    bool changed = false;
    for (unsigned int n = 0; n < 256; n++) {
        uint8_t status = io_inbyte(COM1 + 5);
        if (status & UART_LSR_RX_ERROR) {
            uart_rx_overrun = true;
            changed = true;
        }
        if (!(status & UART_LSR_RX_READY))
            break;
        char ch = (char)io_inbyte(COM1);
        unsigned int next = (uart_rx_head + 1) % UART_RX_CAPACITY;
        if (next == uart_rx_tail) {
            uart_rx_overrun = true;
        } else {
            uart_rx_buf[uart_rx_head] = ch;
            uart_rx_head = next;
        }
        changed = true;
    }
    return changed;
}

static void uart_rx_irq(void)
{
    bool changed = false;
    for (unsigned int n = 0; n < 32; n++) {
        uint8_t iir = io_inbyte(COM1 + 2);
        if (iir & UART_IIR_NONE)
            break;
        spin_lock(&uart_rx_lock);
        changed |= uart_drain_rx_locked();
        spin_unlock(&uart_rx_lock);
        if ((iir & 0x0e) == 0x00)
            (void)io_inbyte(COM1 + 6); /* clear a stray modem-status IRQ */
    }
    if (changed && uart_rx_notify)
        uart_rx_notify();
    set_EOI();
}

void uart_init(void)
{
    uart_ready = false;
    uart_rx_irq_ready = false;
    spin_lock_init(&uart_tx_lock);
    spin_lock_init(&uart_rx_lock);
    uart_rx_head = uart_rx_tail = 0;
    uart_rx_overrun = false;
    uart_rx_notify = NULL;
    io_outbyte(COM1 + 1, 0x00); // Disable UART interrupts.
    io_outbyte(COM1 + 3, 0x80); // Access the baud rate divisor.
    io_outbyte(COM1 + 0, 0x01); // 115200 baud.
    io_outbyte(COM1 + 1, 0x00);
    io_outbyte(COM1 + 3, 0x03); // 8 data bits, no parity, one stop bit.
    io_outbyte(COM1 + 2, 0x87); // Enable FIFO, clear it, trigger RX at 8 bytes.
    io_outbyte(COM1 + 4, 0x03); // DTR and RTS.
    uart_ready = true;
}

bool uart_start_rx_irq(void (*notify)(void))
{
    if (!uart_ready || IoAPIC.RTENumber <= 4)
        return false;
    uart_rx_notify = notify;
    set_handler(4, (uint64_t)uart_rx_irq);
    /* OUT2 gates the PC-compatible COM1 IRQ4 line. */
    io_outbyte(COM1 + 4, 0x0b);
    io_outbyte(COM1 + 1, UART_IER_RX | UART_IER_LINE);
    __atomic_store_n(&uart_rx_irq_ready, true, __ATOMIC_RELEASE);
    enable_irq(4);
    spin_lock(&uart_rx_lock);
    bool pending = uart_drain_rx_locked();
    spin_unlock(&uart_rx_lock);
    if (pending && notify)
        notify();
    return true;
}

bool uart_rx_irq_enabled(void)
{
    return __atomic_load_n(&uart_rx_irq_ready, __ATOMIC_ACQUIRE);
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

static void uart_write_unlocked(const char *buf, size_t len, bool translate_lf)
{
    if (!uart_ready || !buf)
        return;

    for (size_t i = 0; i < len; i++) {
        if (translate_lf && buf[i] == '\n')
            uart_putc('\r');
        uart_putc(buf[i]);
    }
}

static void uart_write_locked(const char *buf, size_t len, bool translate_lf)
{
    if (!uart_ready || !buf)
        return;
    uint64_t flags;
    __asm__ volatile("pushfq; pop %0" : "=r"(flags) :: "memory");
    if (!__atomic_load_n(&multi_core_start, __ATOMIC_ACQUIRE)) {
        spin_lock(&uart_tx_lock);
        uart_write_unlocked(buf, len, translate_lf);
        spin_unlock(&uart_tx_lock);
    } else if (!(flags & (1ULL << 9))) {
        /* A log from an IRQ or an IRQ-disabled critical section must not
         * wait for an interrupted writer holding the output lock. */
        uart_write_unlocked(buf, len, translate_lf);
    } else {
        /* Sending a long serial message takes milliseconds.  Keep IRQ4
         * enabled so the 16-byte hardware RX FIFO can be drained meanwhile. */
        spin_lock_preempt(&uart_tx_lock);
        uart_write_unlocked(buf, len, translate_lf);
        spin_unlock_preempt(&uart_tx_lock);
    }
}

void uart_write(const char *buf, size_t len)
{
    uart_write_locked(buf, len, true);
}

void uart_write_raw(const char *buf, size_t len)
{
    uart_write_locked(buf, len, false);
}

void uart_write_emergency(const char *buf, size_t len)
{
    /* A fatal exception may have interrupted a task holding uart_tx_lock. */
    uart_write_unlocked(buf, len, true);
}

size_t uart_read(char *buf, size_t len, bool *overrun)
{
    if (!uart_ready || !buf || !overrun)
        return 0;

    *overrun = false;
    spin_lock(&uart_rx_lock);
    if (!uart_rx_irq_enabled())
        (void)uart_drain_rx_locked();
    if (uart_rx_overrun) {
        uart_rx_tail = uart_rx_head;
        uart_rx_overrun = false;
        *overrun = true;
        spin_unlock(&uart_rx_lock);
        return 0;
    }
    size_t count = 0;
    while (count < len && uart_rx_tail != uart_rx_head) {
        char ch = uart_rx_buf[uart_rx_tail];
        uart_rx_tail = (uart_rx_tail + 1) % UART_RX_CAPACITY;
        buf[count++] = (ch == '\r') ? '\n' : ch;
    }
    spin_unlock(&uart_rx_lock);
    return count;
}
