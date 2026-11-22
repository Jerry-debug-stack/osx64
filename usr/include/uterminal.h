#ifndef OS_USER_TERMINAL_H
#define OS_USER_TERMINAL_H

#include <stdint.h>

#define ICANON (1U << 0)
#define ECHO   (1U << 1)
#define ISIG   (1U << 2)

#define VINTR  0
#define VERASE 1

typedef struct termios {
    uint32_t c_lflag;
    unsigned char c_cc[2];
} termios_t;

typedef struct tty_size {
    uint16_t rows;
    uint16_t columns;
} tty_size_t;

#endif
