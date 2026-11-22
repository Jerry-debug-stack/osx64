#ifndef OS_USER_TERMINAL_H
#define OS_USER_TERMINAL_H

#include <stdint.h>

#define ICANON (1U << 0)
#define ECHO   (1U << 1)
#define ISIG   (1U << 2)
#define ECHOE  (1U << 3)
#define ECHOK  (1U << 4)
#define ECHOCTL (1U << 5)
#define IEXTEN (1U << 6)
#define NOFLSH (1U << 7)

/* Input flags implemented by the PTY line discipline. */
#define ICRNL  (1U << 0)
#define INLCR  (1U << 1)
#define IGNCR  (1U << 2)

/* Output flags implemented by the PTY output queue. */
#define OPOST  (1U << 0)
#define ONLCR  (1U << 1)
#define TTY_CANONICAL_LINE_MAX 1024

#define VINTR   0
#define VERASE  1
#define VEOF    2
#define VQUIT   3
#define VSUSP   4
#define VKILL   5
#define VWERASE 6
#define VLNEXT  7
#define VREPRINT 8
#define VDISCARD 9
#define VSTART  10
#define VSTOP   11
#define VEOL    12
#define VEOL2   13

typedef struct termios {
    uint32_t c_iflag;
    uint32_t c_oflag;
    uint32_t c_lflag;
    unsigned char c_cc[16];
} termios_t;

typedef struct tty_size {
    uint16_t rows;
    uint16_t columns;
} tty_size_t;

#endif
