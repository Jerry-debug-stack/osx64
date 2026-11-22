#ifndef OS_NEWLIB_TERMIOS_H
#define OS_NEWLIB_TERMIOS_H

#include <sys/types.h>

/*
 * Minimal termios compatibility for osx64.
 *
 * The kernel line discipline currently stores only c_lflag (ICANON, ECHO,
 * ISIG) and three control characters (VINTR, VERASE, VEOF).  The remaining
 * POSIX fields are present for source compatibility but are not programmed
 * into the kernel.
 */

typedef unsigned char cc_t;
typedef unsigned int speed_t;
typedef unsigned int tcflag_t;

#define NCCS 32

struct termios {
    tcflag_t c_iflag;
    tcflag_t c_oflag;
    tcflag_t c_cflag;
    tcflag_t c_lflag;
    cc_t c_line;
    cc_t c_cc[NCCS];
    speed_t c_ispeed;
    speed_t c_ospeed;
};

#define ICANON (1U << 0)
#define ECHO   (1U << 1)
#define ISIG   (1U << 2)

#define VINTR  0
#define VERASE 1
#define VEOF   2

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

#define B38400 0000017

int tcgetattr(int fd, struct termios *termios_p);
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p);

#endif
