#ifndef OS_NEWLIB_SYS_IOCTL_H
#define OS_NEWLIB_SYS_IOCTL_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct winsize {
    uint16_t ws_row;
    uint16_t ws_col;
    uint16_t ws_xpixel;
    uint16_t ws_ypixel;
};

#define TIOCGWINSZ 0x5413
#define TIOCSWINSZ 0x5414

int ioctl(int fd, unsigned long request, ...);

#ifdef __cplusplus
}
#endif

#endif
