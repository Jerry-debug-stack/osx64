#ifndef OS_NEWLIB_TERMIOS_H
#define OS_NEWLIB_TERMIOS_H

#include <sys/types.h>

/*
 * Minimal termios compatibility for osx64.
 *
 * The kernel line discipline stores c_iflag (ICRNL, INLCR, IGNCR),
 * c_oflag (OPOST, ONLCR), c_lflag (ICANON, ECHO, ISIG, ECHOE, ECHOK,
 * IEXTEN, NOFLSH), and the core control characters.  c_cflag and the
 * remaining POSIX fields are present for source compatibility but are not
 * programmed into the kernel.  TIOCGWINSZ/TIOCSWINSZ use the TTY size
 * syscall.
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
#define ECHOE  (1U << 3)
#define ECHOK  (1U << 4)
#define ECHOCTL (1U << 5)
#define IEXTEN (1U << 6)
#define NOFLSH (1U << 7)

#define ICRNL  (1U << 0)
#define INLCR  (1U << 1)
#define IGNCR  (1U << 2)

#define OPOST  (1U << 0)
#define ONLCR  (1U << 1)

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

#define TCSANOW   0
#define TCSADRAIN 1
#define TCSAFLUSH 2

#define B38400 0000017

int tcgetattr(int fd, struct termios *termios_p);
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p);

#endif
